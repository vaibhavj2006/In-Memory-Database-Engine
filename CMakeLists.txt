cmake_minimum_required(VERSION 3.18)
project(memdb CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---- HPX -------------------------------------------------------------------
# Install HPX: sudo apt install libhpx-dev  OR  build from source
#   https://github.com/STEllAR-GROUP/hpx
#
# Then configure with:
#   cmake -DHPX_DIR=/path/to/hpx/lib/cmake/HPX ..
# ---------------------------------------------------------------------------

option(USE_HPX "Build with HPX runtime" ON)

if(USE_HPX)
    find_package(HPX REQUIRED)
    add_executable(memdb_demo src/main.cpp)
    target_include_directories(memdb_demo PRIVATE include)
    target_link_libraries(memdb_demo HPX::hpx HPX::wrap_main HPX::iostreams_component)
    target_compile_options(memdb_demo PRIVATE -O2 -Wall -Wextra)
    message(STATUS "Building WITH HPX runtime")
else()
    # Fallback: standard g++ + pthreads, no HPX
    add_executable(memdb_demo src/main.cpp)
    target_include_directories(memdb_demo PRIVATE include)
    target_compile_definitions(memdb_demo PRIVATE NO_HPX)
    target_link_libraries(memdb_demo pthread)
    target_compile_options(memdb_demo PRIVATE -O2 -Wall -Wextra)
    message(STATUS "Building WITHOUT HPX (fallback mode)")
endif()
