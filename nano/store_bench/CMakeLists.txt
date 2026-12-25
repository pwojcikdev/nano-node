add_executable(
  store_bench
  commands.hpp
  common.hpp
  common.cpp
  entry.cpp
  migrate.cpp
  prepare.cpp
  workloads.cpp)

target_link_libraries(store_bench node Boost::program_options ${PLATFORM_LIBS})

include_directories(${CMAKE_SOURCE_DIR}/submodules)
