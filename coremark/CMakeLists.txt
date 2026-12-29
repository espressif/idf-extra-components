# CoreMark is compiled with aggressive optimization and component-scoped LTO, without
# changing the application's own build configuration:
#
#   srcs --(OBJECT library, -O3 ... -flto -fno-fat-lto-objects)--> LTO objects
#        --(relocatable link: -r -flto -flinker-output=nolto-rel)--> coremark_lto.o
#        --(idf_component_register, external object)-------------> libcoremark.a
#
# Finalizing LTO into a regular relocatable object keeps libcoremark.a linkable into
# applications that do not enable CONFIG_COMPILER_LTO_LINKTIME, and keeps the
# per-function sections that ldgen needs to apply linker.lf (IRAM placement).

set(srcs
    coremark/core_list_join.c
    coremark/core_main.c
    coremark/core_matrix.c
    coremark/core_state.c
    coremark/core_util.c
    port/core_portme.c
)

# Path of the LTO finalization output; it becomes the only source of the component library.
set(coremark_lto_obj "${CMAKE_CURRENT_BINARY_DIR}/coremark_lto.o")

# ESP-IDF includes every component's CMakeLists twice: once in a script-mode pass that
# only collects the component's dependencies and once for the real build.
# Skip the build-only parts in the script pass.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    # linker.lf.in refers to ${COMPONENT_NAME}, so expand it first.
    configure_file(linker.lf.in ${CMAKE_CURRENT_BINARY_DIR}/linker.lf)
    # Mark coremark_lto.o as a precompiled object produced during the build, so CMake
    # archives it as-is instead of treating it as a source to compile.
    set_source_files_properties(${coremark_lto_obj} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
endif()

# The component library holds the LTO-finalized object only: the .c files are compiled by
# the OBJECT library further down.
idf_component_register(SRCS ${coremark_lto_obj}
                       PRIV_INCLUDE_DIRS port coremark
                       LDFRAGMENTS ${CMAKE_CURRENT_BINARY_DIR}/linker.lf
                       PRIV_REQUIRES esp_timer)

# The optimization flags and the component-scoped LTO are GCC-specific (they rely on
# -fshrink-wrap, -ftree-switch-conversion, -flto-partition and -flinker-output). Report
# a clear error for unsupported toolchains instead of cryptic compiler/linker errors.
if(NOT CMAKE_C_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "The coremark component only supports the GNU GCC toolchain "
                        "(CMAKE_C_COMPILER_ID is '${CMAKE_C_COMPILER_ID}').")
endif()

# port/core_portme.h includes the generated coremark_compile_flags.h.
target_include_directories(${COMPONENT_LIB} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

# Override the ESP-IDF defaults (-O2/-Og, -fno-jump-tables, -fno-tree-switch-conversion,
# -fno-shrink-wrap). These options are passed to the compile and to the LTO finalization
# below: with LTO the code is generated at link time, so the link command line needs them
# as well.
set(coremark_opt_options -O3 -fshrink-wrap -fjump-tables -ftree-switch-conversion)

# Expand a compiler flag string that may be a response file reference (@"file" syntax,
# used by ESP-IDF v6 toolchains) into a CMake list of single arguments.
# CMake expands the response file for its own compile and link rules, but the relocatable
# link below runs the compiler driver directly, so the flags have to be spelled out here.
# Non-response input (ESP-IDF 5.x) is split on whitespace.
function(coremark_expand_response_file input output_var)
    set(flags ${input})
    if(flags MATCHES "@\"(.+)\"")
        set(response_file "${CMAKE_MATCH_1}")
        if(EXISTS "${response_file}")
            file(STRINGS "${response_file}" flags)
        else()
            message(FATAL_ERROR
                "ESP-IDF compiler response file does not exist: ${response_file}. "
                "CoreMark cannot be built safely without the complete toolchain flags.")
        endif()
    else()
        separate_arguments(flags)
    endif()
    list(FILTER flags EXCLUDE REGEX "^$")
    # Response files may contain quoted flags ("-specs=path"); strip the quotes.
    list(TRANSFORM flags REPLACE "^\"(.*)\"$" "\\1")
    set(${output_var} ${flags} PARENT_SCOPE)
endfunction()

# Collect the target ABI/ISA flags (-march/-mabi/-mtune) for the relocatable link below,
# which invokes the compiler driver directly instead of using CMake's link rules.
coremark_expand_response_file("${CMAKE_C_FLAGS}" _tc_list)
# Drop flags that are irrelevant for a relocatable link: unexpanded response file
# references, libc specs and preprocessor definitions.
list(FILTER _tc_list EXCLUDE REGEX "^(@|-specs=|-D)")

# Global ESP-IDF compile options, kept as generator expressions so they are read at
# generate time, when every component has contributed its options.
idf_build_get_property(idf_compile_options COMPILE_OPTIONS GENERATOR_EXPRESSION)
idf_build_get_property(idf_c_compile_options C_COMPILE_OPTIONS GENERATOR_EXPRESSION)

# Compile the CoreMark sources with the options we want, independent of the component
# library's own compilation. -fno-fat-lto-objects keeps only the LTO representation in
# these objects; machine code is generated by the relocatable link below.
#
# This is an OBJECT library, i.e. it produces no library of its own: its objects are
# consumed through $<TARGET_OBJECTS:...> by the custom command below. As it is not
# created by idf_component_register, it does not inherit the component's usage
# requirements, so they are copied from ${COMPONENT_LIB} (evaluated at generate time).
add_library(__idf_coremark_lto_objs OBJECT ${srcs})
target_link_libraries(__idf_coremark_lto_objs PRIVATE idf::esp_timer)
target_include_directories(__idf_coremark_lto_objs PRIVATE $<TARGET_PROPERTY:${COMPONENT_LIB},INCLUDE_DIRECTORIES>)
target_compile_definitions(__idf_coremark_lto_objs PRIVATE $<TARGET_PROPERTY:${COMPONENT_LIB},COMPILE_DEFINITIONS>)
target_compile_options(__idf_coremark_lto_objs PRIVATE
                       ${idf_compile_options}
                       ${idf_c_compile_options}
                       ${coremark_opt_options}
                       -flto -fno-fat-lto-objects)

# Finalize component-scoped LTO into a regular relocatable object:
#   -r                          partial link (like ld -r), not an executable
#   -flto                       run the LTO plugin: optimize and generate code across all
#                               CoreMark objects here
#   -flinker-output=nolto-rel   generate code now and strip the LTO intermediate code, so
#                               a non-LTO application can link libcoremark.a without the
#                               LTO plugin
#   -flto-partition=one         keep everything in one partition for best cross-file inlining
#   -ffunction-sections/-fdata-sections
#                               keep per-function sections for --gc-sections and ldgen
#   -nostdlib                   nothing to resolve yet, this is a partial link
# $<TARGET_OBJECTS:...> expands to the objects produced by the OBJECT library. Using the
# same expression in DEPENDS gives the custom command file-level dependencies on those
# objects, so LTO is re-run whenever any CoreMark source is recompiled.
add_custom_command(
    OUTPUT ${coremark_lto_obj}
    COMMAND ${CMAKE_C_COMPILER}
            ${_tc_list}
            ${coremark_opt_options}
            -ffunction-sections -fdata-sections
            -flto -flinker-output=nolto-rel -flto-partition=one
            -r -nostdlib
            -o ${coremark_lto_obj}
            $<TARGET_OBJECTS:__idf_coremark_lto_objs>
    DEPENDS $<TARGET_OBJECTS:__idf_coremark_lto_objs>
    COMMAND_EXPAND_LISTS
    VERBATIM
)

# Generate coremark_compile_flags.h, which provides COMPILER_FLAGS for the benchmark
# report in core_main.c. It lists the flags that are actually in effect for the CoreMark
# objects: target ABI/ISA flags, global ESP-IDF options and the options that override them
# (coremark_opt_options). Flags that do not affect code generation (-D/-W/-I/-g/
# -fmacro-prefix-map/-specs=) and ESP-IDF defaults that coremark_opt_options overrides
# (-O*, -fno-lto, -fno-jump-tables, -fno-tree-switch-conversion, -fno-shrink-wrap) are
# dropped; the overriding options are appended in the order they appear on the compile
# command line.
set(coremark_report_exclude_regex
    "^($|-(D|W|I|g|O|fmacro|specs=|flto|fno-lto|fno-jump-tables|fno-tree-switch-conversion|fno-shrink-wrap))")
set(coremark_reported_options ${coremark_opt_options} -flto)
set(coremark_compiler_flags
    "$<JOIN:$<FILTER:$<GENEX_EVAL:${_tc_list};${idf_compile_options};${idf_c_compile_options}>,EXCLUDE,${coremark_report_exclude_regex}>, > $<JOIN:${coremark_reported_options}, >")
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/coremark_compile_flags.h
     CONTENT "/* Generated by CMake, do not edit */\n#define COMPILER_FLAGS \"${coremark_compiler_flags}\"\n")
