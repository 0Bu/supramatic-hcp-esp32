cmake_minimum_required(VERSION 3.16)
project(${ULP_APP_NAME} LANGUAGES C CXX ASM)
add_executable(${ULP_APP_NAME} engine.cpp)
target_compile_definitions(${ULP_APP_NAME} PRIVATE SUPRAMATIC_ULP_CORE=1)
include(IDFULPProject)
ulp_apply_default_options(${ULP_APP_NAME})
ulp_apply_default_sources(${ULP_APP_NAME})
target_link_options(${ULP_APP_NAME} PRIVATE
    -Wl,--undefined=layout -Wl,--undefined=shared -Wl,--undefined=memcpy -Wl,--undefined=memset)
target_link_options(${ULP_APP_NAME} PRIVATE -flto -msave-restore -fstack-usage)
target_compile_options(${ULP_APP_NAME} PRIVATE -Oz -flto -msave-restore -fno-builtin-memcpy
    -fno-jump-tables -mshorten-memrefs
    $<$<COMPILE_LANGUAGE:CXX>:-std=c++17;-fno-exceptions;-fno-rtti;-fno-threadsafe-statics;-fno-strict-aliasing>
    -fstack-usage)
set_source_files_properties(engine.cpp PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror")
# Keep strict first-party warnings without rewriting the pinned SDK's C sources.
get_target_property(sdk_includes ${ULP_APP_NAME} INCLUDE_DIRECTORIES)
foreach(path IN LISTS sdk_includes)
    if(path MATCHES "^${IDF_PATH}/")
        target_include_directories(${ULP_APP_NAME} SYSTEM PRIVATE "${path}")
    endif()
endforeach()
ulp_add_build_binary_targets(${ULP_APP_NAME})
