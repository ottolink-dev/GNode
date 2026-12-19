project(
  gnode
  VERSION 0.0.1
  LANGUAGES CXX
  DESCRIPTION
    "A generic node-based data structure for node graph programming in C++.")

set(GNODE_SOURCES
    src/graph.cpp
    src/graph_worker.cpp
    src/link.cpp
    src/logger.cpp
    src/node.cpp
    src/subgraph.cpp
    src/thread_pool.cpp)

add_library(${PROJECT_NAME} STATIC ${GNODE_SOURCES})

target_include_directories(${PROJECT_NAME} PUBLIC ${PROJECT_SOURCE_DIR}/include)

if(MSVC)
  target_compile_options(${PROJECT_NAME} PRIVATE /W4)
else()
  target_compile_options(${PROJECT_NAME} PRIVATE -Wall -Wextra)
endif()

set_target_properties(${PROJECT_NAME} PROPERTIES VERSION ${PROJECT_VERSION})

target_link_libraries(
  ${PROJECT_NAME}
  PUBLIC spdlog::spdlog
  PRIVATE demekgraph)
