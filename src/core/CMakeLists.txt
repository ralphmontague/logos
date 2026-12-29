add_library(logos_core INTERFACE)

target_include_directories(logos_core INTERFACE
    ${CMAKE_SOURCE_DIR}/include
)

# HeapStack and Deep (include/logos/core/heap_stack.hpp): the laws, Memoria's tests.
add_executable(core_exerciser_heap_stack exerciser_heap_stack.cpp)
target_link_libraries(core_exerciser_heap_stack PRIVATE logos_core pthread)
