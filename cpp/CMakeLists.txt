cmake_minimum_required(VERSION 3.25)
project(ptah_provider_cpp LANGUAGES CXX)

find_package(Protobuf REQUIRED)
find_package(gRPC CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)

set(protocol "${CMAKE_CURRENT_SOURCE_DIR}/../proto")
set(generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${generated}")
set(grpc_sources)
foreach(name IN ITEMS provider grpc_broker grpc_controller grpc_stdio)
  set(outputs
    "${generated}/${name}.pb.cc" "${generated}/${name}.pb.h"
    "${generated}/${name}.grpc.pb.cc" "${generated}/${name}.grpc.pb.h")
  add_custom_command(
    OUTPUT ${outputs}
    COMMAND protobuf::protoc "--proto_path=${protocol}" "--cpp_out=${generated}"
      "--grpc_out=${generated}" "--plugin=protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>"
      "${protocol}/${name}.proto"
    DEPENDS "${protocol}/${name}.proto" gRPC::grpc_cpp_plugin
    VERBATIM)
  list(APPEND grpc_sources ${outputs})
endforeach()

add_library(provider_protocol STATIC ${grpc_sources})
target_include_directories(provider_protocol PUBLIC "${generated}")
target_link_libraries(provider_protocol PUBLIC protobuf::libprotobuf gRPC::grpc++)

add_executable(ptah-provider-cpp main.cc provider.cc)
# protoc 3 on Ubuntu 24.04 emits accessors named requires from provider.proto.
# That spelling is reserved in C++20.
set_target_properties(provider_protocol ptah-provider-cpp PROPERTIES
  CXX_STANDARD 17 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
target_compile_options(ptah-provider-cpp PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(ptah-provider-cpp PRIVATE provider_protocol OpenSSL::Crypto SQLite::SQLite3 Threads::Threads)
