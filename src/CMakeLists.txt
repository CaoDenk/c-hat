find_package(argparse CONFIG REQUIRED)

add_subdirectory(lexer)
add_subdirectory(ast)
add_subdirectory(parser)
add_subdirectory(types)
add_subdirectory(semantic)
add_subdirectory(codegen)
add_subdirectory(llvm)

# C^ 异常处理运行时（setjmp/longjmp 协作式，自包含）。
# 链接进编译器自身（供 JIT --run 通过 addExternalSymbol 解析），
# 同时由 main.cpp 在原生链接生成程序时按编译器 exe 目录引用。
add_library(chx_eh_runtime STATIC runtime/chx_eh_runtime.cpp chx_eh_runtime.asm)
target_include_directories(chx_eh_runtime PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# 与编译器可执行文件同目录输出，便于原生链接时按 exe 目录推导库路径
set_target_properties(chx_eh_runtime PROPERTIES
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/src/$<CONFIG>")

add_executable(c_hat_compiler main.cpp)
target_include_directories(c_hat_compiler PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(c_hat_compiler PRIVATE lexer ast parser types semantic code_generator llvm_codegen argparse::argparse chx_eh_runtime)

# 检查 LLD 是否可用
if(LLD_COFF AND LLD_COMMON)
    message(STATUS "Enabling LLD linker support")
    target_compile_definitions(c_hat_compiler PRIVATE USE_LLD)
    target_include_directories(c_hat_compiler PRIVATE ${LLVM_INCLUDE_DIRS})
endif()

# 显式添加 diaguids.lib 链接（如果存在）
if(WIN32)
    if(EXISTS "C:/Program Files/Microsoft Visual Studio/18/Community/DIA SDK/lib/amd64/diaguids.lib")
        target_link_libraries(c_hat_compiler PRIVATE "C:/Program Files/Microsoft Visual Studio/18/Community/DIA SDK/lib/amd64/diaguids.lib")
        message(STATUS "Found diaguids.lib: C:/Program Files/Microsoft Visual Studio/18/Community/DIA SDK/lib/amd64/diaguids.lib")
    elseif(EXISTS "C:/Program Files (x86)/Microsoft Visual Studio/2019/Professional/DIA SDK/lib/amd64/diaguids.lib")
        target_link_libraries(c_hat_compiler PRIVATE "C:/Program Files (x86)/Microsoft Visual Studio/2019/Professional/DIA SDK/lib/amd64/diaguids.lib")
        message(STATUS "Found diaguids.lib: C:/Program Files (x86)/Microsoft Visual Studio/2019/Professional/DIA SDK/lib/amd64/diaguids.lib")
    endif()
endif()
