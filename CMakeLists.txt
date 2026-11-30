cmake_minimum_required(VERSION 3.20)
project(blockchain_cpp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(OpenSSL REQUIRED)
find_package(nlohmann_json REQUIRED)
find_package(Threads REQUIRED)
find_library(LEVELDB_LIB leveldb REQUIRED)

file(GLOB CORE_SOURCES CONFIGURE_DEPENDS src/*.cpp)
list(REMOVE_ITEM CORE_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/rpcClient.cpp)

add_library(core STATIC ${CORE_SOURCES})
target_include_directories(core PUBLIC include)
target_link_libraries(core PUBLIC OpenSSL::Crypto nlohmann_json::nlohmann_json Threads::Threads ${LEVELDB_LIB})

add_executable(blockchain main.cpp)
target_link_libraries(blockchain PRIVATE core)

add_executable(blockchain-rpc src/rpcClient.cpp)
target_link_libraries(blockchain-rpc PRIVATE core)
