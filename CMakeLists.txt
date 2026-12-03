cmake_minimum_required(VERSION 3.16)
project(control_acceso CXX)

set(CMAKE_CXX_STANDARD 17)

find_package(OpenCV REQUIRED)

add_executable(control_acceso src/main.cpp)
target_link_libraries(control_acceso PRIVATE ${OpenCV_LIBS} mysqlcppconn)

# Mantiene las rutas de los modelos válidas al ejecutar desde build/.
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/models")
configure_file(models/face_detection_yunet_2023mar.onnx
               models/face_detection_yunet_2023mar.onnx COPYONLY)
configure_file(models/face_recognition_sface_2021dec.onnx
               models/face_recognition_sface_2021dec.onnx COPYONLY)
