# 设置 CMake 的最低版本要求
cmake_minimum_required(VERSION 3.10)

# 设置项目名称
project(qmem)

# 设置 C 标准为 C11
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED True)

# 指定使用 GCC 作为 C 和 C++ 编译器
set(CMAKE_C_COMPILER gcc)
set(CMAKE_CXX_COMPILER g++)

# 添加可执行文件
add_executable(qmem main.c qmem.c)

# 添加测试可执行文件
add_executable(test_qmem test/test_qmem.c qmem.c)
target_include_directories(test_qmem PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# 使用内置 memcpy 实现的测试变体（面向无 libc 依赖的嵌入式场景）
add_executable(test_qmem_nolibc test/test_qmem.c qmem.c)
target_include_directories(test_qmem_nolibc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(test_qmem_nolibc PRIVATE QMEM_LIBC_UNDEPENDENT)

# 如果有库文件，可以添加库
# add_library(my_library STATIC my_library.c)

# 如果需要链接库，可以使用 target_link_libraries
# target_link_libraries(qmem my_library)

# 启用测试
enable_testing()
add_test(NAME QMemTests COMMAND test_qmem)
add_test(NAME QMemTestsNoLibc COMMAND test_qmem_nolibc)