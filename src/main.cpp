#include <opencv2/opencv.hpp>
#include <opencv2/objdetect/face.hpp>
#include <iostream>
#include <string>
#include <vector>
#include <chrono>
#include <unordered_map>
#include <memory>
#include <algorithm>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <utility>

// --- MySQL Connector/C++ (paquete libmysqlcppconn-dev) ---
#include <mysql_driver.h>
#include <mysql_connection.h>
#include <cppconn/prepared_statement.h>
#include <cppconn/resultset.h>
#include <cppconn/exception.h>

// Datos de conexión (los mismos del docker-compose.yml)
static const char* DB_HOST = "tcp://127.0.0.1:3306";
static const char* DB_USER = "acceso";
static const char* DB_PASS = "acceso123";
static const char* DB_NAME = "control_acceso";

using Reloj = std::chrono::steady_clock;

struct Muestra {
    std::string nombre;
    cv::Mat feat;
};

struct Acceso {
    std::string nombre;
    std::string fecha;
    std::string hora;
    bool permitido;
};

std::pair<std::string, std::string> fechaHoraActual() {
    const std::time_t ahora = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &ahora);
#else
    localtime_r(&ahora, &local);
#endif
    std::ostringstream fecha, hora;
    fecha << std::put_time(&local, "%d/%m/%Y");
    hora << std::put_time(&local, "%H:%M:%S");
    return {fecha.str(), hora.str()};
}

// ---------------------------------------------------------------
// Galería de rostros (archivo galeria.yml)
// ---------------------------------------------------------------
void guardarGaleria(const std::vector<Muestra>& g) {
    cv::FileStorage fs("../galeria.yml", cv::FileStorage::WRITE);
    fs << "muestras" << "[";
    for (auto& m : g) {
        fs << "{" << "nombre" << m.nombre << "feat" << m.feat << "}";
    }
    fs << "]";
}

std::vector<Muestra> cargarGaleria() {
    std::vector<Muestra> g;
    cv::FileStorage fs("../galeria.yml", cv::FileStorage::READ);
    if (!fs.isOpened()) return g;

    cv::FileNode node = fs["muestras"];
    for (auto it = node.begin(); it != node.end(); ++it) {
        Muestra m;
        (*it)["nombre"] >> m.nombre;
        (*it)["feat"] >> m.feat;
        g.push_back(m);
    }
    return g;
}

// Borra todas las muestras de una persona y devuelve cuántas eliminó
size_t borrarPersona(std::vector<Muestra>& g, const std::string& nombre) {
    size_t antes = g.size();
    g.erase(std::remove_if(g.begin(), g.end(),
            [&](const Muestra& m) { return m.nombre == nombre; }),
            g.end());
    size_t eliminadas = antes - g.size();
    if (eliminadas > 0) guardarGaleria(g);
    return eliminadas;
}

// ---------------------------------------------------------------
// Base de datos MySQL
// Si la BD no está disponible, el sistema sigue reconociendo rostros
// y reintenta conectarse cada 10 segundos.
// ---------------------------------------------------------------
class BaseDatos {
public:
    bool conectar() {
        ultimoIntento = Reloj::now();
        try {
            sql::mysql::MySQL_Driver* driver = sql::mysql::get_mysql_driver_instance();
            con.reset(driver->connect(DB_HOST, DB_USER, DB_PASS));
            con->setSchema(DB_NAME);
            std::cout << "[BD] Conectado a MySQL.\n";
            return true;
        } catch (sql::SQLException& e) {
            std::cerr << "[BD] No se pudo conectar: " << e.what() << "\n";
            con.reset();
            return false;
        }
    }

    // Devuelve el id de la persona (la crea si no existe). 0 = sin BD / error.
    int idPersona(const std::string& nombre) {
        auto it = cache.find(nombre);
        if (it != cache.end()) return it->second;
        if (!asegurarConexion()) return 0;
        try {
            {
                std::unique_ptr<sql::PreparedStatement> ins(con->prepareStatement(
                    "INSERT IGNORE INTO personas (nombre) VALUES (?)"));
                ins->setString(1, nombre);
                ins->executeUpdate();
            }
            std::unique_ptr<sql::PreparedStatement> sel(con->prepareStatement(
                "SELECT id FROM personas WHERE nombre = ?"));
            sel->setString(1, nombre);
            std::unique_ptr<sql::ResultSet> rs(sel->executeQuery());
            if (rs->next()) {
                int id = rs->getInt("id");
                cache[nombre] = id;
                return id;
            }
        } catch (sql::SQLException& e) {
            fallo(e);
        }
        return 0;
    }

    // personaId = 0 -> se guarda NULL (rostro desconocido)
    bool registrarAcceso(int personaId, bool permitido, double similitud) {
        if (!asegurarConexion()) return false;
        try {
            std::unique_ptr<sql::PreparedStatement> ps(con->prepareStatement(
                "INSERT INTO accesos (persona_id, resultado, similitud) VALUES (?, ?, ?)"));
            if (personaId > 0) ps->setInt(1, personaId);
            else               ps->setNull(1, sql::DataType::INTEGER);
            ps->setString(2, permitido ? "PERMITIDO" : "DENEGADO");
            ps->setDouble(3, similitud);
            ps->executeUpdate();
            return true;
        } catch (sql::SQLException& e) {
            fallo(e);
        }
        return false;
    }

    std::vector<Acceso> historialReciente(int limite = 10) {
        std::vector<Acceso> historial;
        if (!asegurarConexion()) return historial;
        try {
            std::unique_ptr<sql::PreparedStatement> ps(con->prepareStatement(
                "SELECT COALESCE(p.nombre, 'Desconocido') AS nombre, "
                "DATE_FORMAT(a.fecha_hora, '%d/%m/%Y') AS fecha, "
                "DATE_FORMAT(a.fecha_hora, '%H:%i:%s') AS hora, a.resultado "
                "FROM accesos a LEFT JOIN personas p ON p.id = a.persona_id "
                "ORDER BY a.fecha_hora DESC, a.id DESC LIMIT ?"));
            ps->setInt(1, limite);
            std::unique_ptr<sql::ResultSet> rs(ps->executeQuery());
            while (rs->next()) {
                historial.push_back({
                    rs->getString("nombre"), rs->getString("fecha"),
                    rs->getString("hora"), rs->getString("resultado") == "PERMITIDO"
                });
            }
        } catch (sql::SQLException& e) {
            fallo(e);
        }
        return historial;
    }

    bool conectado() const {
        return static_cast<bool>(con);
    }

private:
    std::unique_ptr<sql::Connection> con;
    std::unordered_map<std::string, int> cache;
    Reloj::time_point ultimoIntento = Reloj::now() - std::chrono::hours(1);

    bool asegurarConexion() {
        if (con) return true;
        if (Reloj::now() - ultimoIntento < std::chrono::seconds(10)) return false;
        return conectar();
    }

    void fallo(sql::SQLException& e) {
        std::cerr << "[BD] Error: " << e.what() << "\n";
        con.reset();          // se reintentará la conexión más adelante
    }
};

// ---------------------------------------------------------------
// Interfaz: video en vivo + historial de accesos
// ---------------------------------------------------------------
std::string acortar(const std::string& texto, size_t maximo) {
    return texto.size() <= maximo ? texto : texto.substr(0, maximo - 3) + "...";
}

cv::Mat crearInterfaz(const cv::Mat& frame, const std::vector<Acceso>& historial,
                      bool bdConectada) {
    const int ancho = 1280, alto = 720;
    const cv::Scalar fondo(24, 27, 32), panel(37, 41, 48), tenue(165, 171, 181);
    cv::Mat interfaz(alto, ancho, CV_8UC3, fondo);

    cv::putText(interfaz, "CONTROL DE ACCESO FACIAL", {32, 48},
                cv::FONT_HERSHEY_SIMPLEX, 0.85, cv::Scalar(245, 245, 245), 2);
    cv::putText(interfaz, bdConectada ? "Base de datos conectada" : "Base de datos sin conexion",
                {32, 76}, cv::FONT_HERSHEY_SIMPLEX, 0.48,
                bdConectada ? cv::Scalar(100, 210, 130) : cv::Scalar(80, 170, 245), 1);

    const cv::Rect zonaVideo(32, 96, 800, 580);
    cv::rectangle(interfaz, zonaVideo, panel, cv::FILLED);
    if (!frame.empty()) {
        const double escala = std::min(
            static_cast<double>(zonaVideo.width) / frame.cols,
            static_cast<double>(zonaVideo.height) / frame.rows);
        cv::Mat ajustado;
        cv::resize(frame, ajustado, cv::Size(), escala, escala);
        const int x = zonaVideo.x + (zonaVideo.width - ajustado.cols) / 2;
        const int y = zonaVideo.y + (zonaVideo.height - ajustado.rows) / 2;
        ajustado.copyTo(interfaz(cv::Rect(x, y, ajustado.cols, ajustado.rows)));
    }

    const cv::Rect zonaHistorial(856, 24, 392, 652);
    cv::rectangle(interfaz, zonaHistorial, panel, cv::FILLED);
    cv::putText(interfaz, "ULTIMOS ACCESOS", {880, 64},
                cv::FONT_HERSHEY_SIMPLEX, 0.65, cv::Scalar(245, 245, 245), 2);
    cv::putText(interfaz, "Nombre", {880, 102}, cv::FONT_HERSHEY_SIMPLEX, 0.43, tenue, 1);
    cv::putText(interfaz, "Fecha", {1052, 102}, cv::FONT_HERSHEY_SIMPLEX, 0.43, tenue, 1);
    cv::putText(interfaz, "Hora", {1162, 102}, cv::FONT_HERSHEY_SIMPLEX, 0.43, tenue, 1);
    cv::line(interfaz, {880, 112}, {1224, 112}, cv::Scalar(70, 75, 84), 1);

    if (historial.empty()) {
        cv::putText(interfaz, "Aun no hay accesos registrados", {880, 154},
                    cv::FONT_HERSHEY_SIMPLEX, 0.43, tenue, 1);
    }
    for (size_t i = 0; i < historial.size() && i < 10; ++i) {
        const int y = 143 + static_cast<int>(i) * 51;
        const auto& acceso = historial[i];
        const cv::Scalar estado = acceso.permitido ? cv::Scalar(100, 210, 130)
                                                    : cv::Scalar(95, 105, 235);
        cv::circle(interfaz, {884, y - 5}, 4, estado, cv::FILLED);
        cv::putText(interfaz, acortar(acceso.nombre, 17), {896, y},
                    cv::FONT_HERSHEY_SIMPLEX, 0.43, cv::Scalar(235, 235, 235), 1);
        cv::putText(interfaz, acceso.fecha, {1052, y},
                    cv::FONT_HERSHEY_SIMPLEX, 0.38, cv::Scalar(210, 213, 218), 1);
        cv::putText(interfaz, acceso.hora, {1162, y},
                    cv::FONT_HERSHEY_SIMPLEX, 0.38, cv::Scalar(210, 213, 218), 1);
        cv::putText(interfaz, acceso.permitido ? "PERMITIDO" : "DENEGADO", {896, y + 19},
                    cv::FONT_HERSHEY_SIMPLEX, 0.36, estado, 1);
        cv::line(interfaz, {880, y + 29}, {1224, y + 29}, cv::Scalar(55, 60, 68), 1);
    }

    cv::putText(interfaz, "R: registrar   D: borrar   ESC: salir", {880, 650},
                cv::FONT_HERSHEY_SIMPLEX, 0.4, tenue, 1);
    return interfaz;
}

// ---------------------------------------------------------------
// Programa principal
// ---------------------------------------------------------------
int main() {
    const double UMBRAL = 0.363;
    const auto ESPERA_REGISTRO = std::chrono::seconds(5);   // evita una fila por fotograma

    cv::VideoCapture cap(0);
    if (!cap.isOpened()) {
        std::cerr << "Error: No se pudo abrir la cámara.\n";
        return 1;
    }

    auto detector = cv::FaceDetectorYN::create(
        "models/face_detection_yunet_2023mar.onnx", "",
        cv::Size(320, 320), 0.9f, 0.3f, 5000);

    auto reconocedor = cv::FaceRecognizerSF::create(
        "models/face_recognition_sface_2021dec.onnx", "");

    auto galeria = cargarGaleria();
    std::cout << "Galería cargada. Muestras registradas: " << galeria.size() << "\n";

    BaseDatos bd;
    bd.conectar();
    std::vector<Acceso> historial = bd.historialReciente();
    auto ultimaActualizacionHistorial = Reloj::now();

    // Última vez que se guardó un acceso por identidad ("Jordan", "Desconocido", ...)
    std::unordered_map<std::string, Reloj::time_point> ultimoRegistro;

    cv::Mat frame, faces;

    std::cout << "Sistema listo. Teclas: 'r' registrar rostro, 'd' borrar persona, 'ESC' salir.\n";

    while (cap.read(frame)) {
        detector->setInputSize(frame.size());
        detector->detect(frame, faces);

        for (int i = 0; i < faces.rows; i++) {
            cv::Mat alineado, feat;
            reconocedor->alignCrop(frame, faces.row(i), alineado);
            reconocedor->feature(alineado, feat);
            feat = feat.clone();

            double mejor = -1;
            std::string quien = "Desconocido";

            for (auto& m : galeria) {
                double s = reconocedor->match(feat, m.feat, cv::FaceRecognizerSF::FR_COSINE);
                if (s > mejor) {
                    mejor = s;
                    quien = m.nombre;
                }
            }

            bool permitido = mejor >= UMBRAL;
            std::string identidadFinal = permitido ? quien : "Desconocido";

            // --- Registro del acceso en MySQL (máximo uno cada 5 s por identidad) ---
            auto ahora = Reloj::now();
            auto previo = ultimoRegistro.find(identidadFinal);
            if (previo == ultimoRegistro.end() || ahora - previo->second >= ESPERA_REGISTRO) {
                ultimoRegistro[identidadFinal] = ahora;
                int pid = permitido ? bd.idPersona(identidadFinal) : 0;
                const bool guardado = bd.registrarAcceso(pid, permitido, mejor);
                auto [fecha, hora] = fechaHoraActual();
                historial.insert(historial.begin(), {identidadFinal, fecha, hora, permitido});
                if (historial.size() > 10) historial.resize(10);
                std::cout << "[ACCESO] " << (permitido ? "PERMITIDO: " : "DENEGADO: ")
                          << identidadFinal << " (similitud " << mejor << ")"
                          << (guardado ? "\n" : " [pendiente: BD no disponible]\n");
            }

            // --- Dibujo en pantalla ---
            cv::Rect box(
                (int)faces.at<float>(i, 0), (int)faces.at<float>(i, 1),
                (int)faces.at<float>(i, 2), (int)faces.at<float>(i, 3)
            );

            cv::Scalar color = permitido ? cv::Scalar(0, 255, 0) : cv::Scalar(0, 0, 255);
            cv::rectangle(frame, box, color, 2);

            std::string texto = permitido ? quien + " (" + std::to_string(mejor).substr(0, 4) + ")" : "DENEGADO";
            cv::putText(frame, texto, {box.x, box.y - 8}, cv::FONT_HERSHEY_SIMPLEX, 0.6, color, 2);
        }

        if (Reloj::now() - ultimaActualizacionHistorial >= std::chrono::seconds(2)) {
            auto desdeBd = bd.historialReciente();
            if (!desdeBd.empty()) historial = std::move(desdeBd);
            ultimaActualizacionHistorial = Reloj::now();
        }

        cv::Mat interfaz = crearInterfaz(frame, historial, bd.conectado());
        cv::imshow("Control de Acceso - Biometria", interfaz);

        int k = cv::waitKey(1);
        if (k == 27) break; // ESC para salir

        // Tecla 'r': registrar nuevo usuario si hay exactamente 1 rostro en pantalla
        if (k == 'r' && faces.rows == 1) {
            std::string nombre;
            std::cout << "\nIntroduce el nombre de la persona a registrar: ";
            std::cin >> nombre;

            int capturadas = 0;
            std::cout << "Capturando 10 muestras... Mueve ligeramente la cabeza.\n";

            while (capturadas < 10 && cap.read(frame)) {
                detector->setInputSize(frame.size());
                detector->detect(frame, faces);

                if (faces.rows != 1) continue; // Asegurar que solo hay un rostro

                cv::Mat alineado, feat;
                reconocedor->alignCrop(frame, faces.row(0), alineado);
                reconocedor->feature(alineado, feat);

                galeria.push_back({nombre, feat.clone()});
                capturadas++;

                cv::putText(frame, "Registrando... " + std::to_string(capturadas) + "/10",
                            {30, 50}, cv::FONT_HERSHEY_SIMPLEX, 0.8, cv::Scalar(255, 255, 0), 2);
                cv::Mat interfazRegistro = crearInterfaz(frame, historial, bd.conectado());
                cv::imshow("Control de Acceso - Biometria", interfazRegistro);
                cv::waitKey(300);
            }

            guardarGaleria(galeria);
            bd.idPersona(nombre);   // crea a la persona en la tabla `personas`
            std::cout << "¡Usuario " << nombre << " registrado con éxito!\n\n";
        }

        // Tecla 'd': borrar a una persona de la galería
        // (su historial de accesos en MySQL se conserva)
        if (k == 'd') {
            std::string nombre;
            std::cout << "\nNombre de la persona a borrar: ";
            std::cin >> nombre;

            size_t eliminadas = borrarPersona(galeria, nombre);
            if (eliminadas > 0)
                std::cout << "Se borró a " << nombre << " (" << eliminadas << " muestras).\n\n";
            else
                std::cout << "No se encontró a nadie con el nombre \"" << nombre
                          << "\" (distingue mayúsculas).\n\n";
        }
    }

    return 0;
}
