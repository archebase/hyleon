find_package(Protobuf CONFIG REQUIRED)

add_library(hyleon_dag_proto STATIC
    proto/hyleon/dag/v1/plan.pb.cc
    proto/hyleon/scenario/add_index/v1/add_index.pb.cc)
target_include_directories(hyleon_dag_proto PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/proto>"
    "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:include>")
target_link_libraries(hyleon_dag_proto PUBLIC protobuf::libprotobuf)

find_package(gRPC CONFIG REQUIRED)
add_library(hyleon_exchange_proto STATIC
    proto/arrow/flight/protocol/Flight.pb.cc
    proto/arrow/flight/protocol/Flight.grpc.pb.cc)
target_include_directories(hyleon_exchange_proto PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/proto>"
    "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:include>")
target_link_libraries(hyleon_exchange_proto PUBLIC protobuf::libprotobuf gRPC::grpc++)

add_library(hyleon_dag_core STATIC
    operator.cpp
    observation.cpp
    plan_renderer.cpp
    ../sql/operators/exchange/exchange_writer.cpp
    ../sql/operators/exchange/exchange_reader.cpp)
target_include_directories(hyleon_dag_core PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/proto>"
    "$<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:include>")
target_link_libraries(hyleon_dag_core PUBLIC hyleon_common hyleon_dag_proto)
