cmake_minimum_required(VERSION 3.16)

# add all the components from the root directory of the repo
get_filename_component(root_dir "${CMAKE_CURRENT_LIST_DIR}/../../.." REALPATH)
file(GLOB component_cmakelists_files ${root_dir}/*/CMakeLists.txt)

# convert to absolute paths
set(component_dirs)
set(component_names)
foreach(component_cmakelists_file ${component_cmakelists_files})
    get_filename_component(component_dir ${component_cmakelists_file} DIRECTORY)
    get_filename_component(component_name ${component_dir} NAME)
    # skip touch_element because it does not support esp32
    if(${component_name} STREQUAL "touch_element")
        continue()
    endif()
    # skip esp_lcd_sim because it only supports linux
    if(${component_name} STREQUAL "esp_lcd_sim")
        continue()
    endif()
    # skip coremark because it only supports the GCC toolchain
    if(${component_name} STREQUAL "coremark")
        continue()
    endif()
    if(${component_name} STREQUAL "test_app")
        continue()
    endif()
    list(APPEND component_names ${component_name})
    list(APPEND component_dirs ${component_dir})
endforeach()

set(EXTRA_COMPONENT_DIRS ${component_dirs})

# Generate idf.py clang-check arguments from the repository root .clang-tidy so
# excluded third-party code, generated code, and submodules stay in one place.
if(NOT PYTHON)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(PYTHON "${Python3_EXECUTABLE}")
endif()
set(clang_check_args_file ${CMAKE_CURRENT_BINARY_DIR}/clang_check_args)
execute_process(
    COMMAND "${PYTHON}" "${CMAKE_CURRENT_LIST_DIR}/../generate_args.py"
        --root "${root_dir}"
        --output "${clang_check_args_file}"
    RESULT_VARIABLE gen_args_result
)
if(NOT gen_args_result EQUAL 0)
    message(FATAL_ERROR "Failed to generate ${clang_check_args_file}")
endif()

# actual project definition...
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(test_app)
