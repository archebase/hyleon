find_package(Protobuf CONFIG REQUIRED)
find_package(gRPC CONFIG REQUIRED)

add_library(hyleon_dag_proto STATIC
    proto/hyleon/dag/v1/plan.pb.cc
    proto/arrow/flight/protocol/Flight.pb.cc
    proto/arrow/flight/protocol/Flight.grpc.pb.cc
    proto/hyleon/scenario/add_index/v1/add_index.pb.cc)
target_include_directories(hyleon_dag_proto PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/proto>"
    "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:include>")
target_link_libraries(hyleon_dag_proto PUBLIC protobuf::libprotobuf gRPC::grpc++)

add_library(hyleon_dag_core STATIC
    task.cpp
    exchange.cpp)
target_include_directories(hyleon_dag_core PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/proto>"
    "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:include>")
target_link_libraries(hyleon_dag_core PUBLIC hyleon_common hyleon_dag_proto gRPC::grpc++)
