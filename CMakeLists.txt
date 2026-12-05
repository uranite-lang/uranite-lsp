cmake_minimum_required( VERSION 3.22 )

enable_testing()

project( UraniteLSP
    DESCRIPTION "Language server for the Uranite programming language"
    VERSION 2026.12
    LANGUAGES C CXX
)

set( CMAKE_CXX_STANDARD 17 )
set( CMAKE_CXX_STANDARD_REQUIRED ON )
include( GNUInstallDirs )

# The tree-sitter queries live in the grammar repository; they are embedded at
# build time so an installed server never depends on the source tree.
set( URANITE_TSITTER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../uranite-tsitter" CACHE PATH
     "Uranite tree-sitter grammar root" )

find_program( LLVM_CONFIG NAMES llvm-config llvm-config-19 REQUIRED )
execute_process( COMMAND ${LLVM_CONFIG} --includedir OUTPUT_VARIABLE LLVM_INCLUDEDIR OUTPUT_STRIP_TRAILING_WHITESPACE )
execute_process( COMMAND ${LLVM_CONFIG} --cxxflags OUTPUT_VARIABLE LLVM_CXXFLAGS OUTPUT_STRIP_TRAILING_WHITESPACE )
separate_arguments( LLVM_CXXFLAGS_LIST NATIVE_COMMAND "${LLVM_CXXFLAGS}" )
list( FILTER LLVM_CXXFLAGS_LIST EXCLUDE REGEX "^-std=" )
execute_process( COMMAND ${LLVM_CONFIG} --libdir OUTPUT_VARIABLE LLVM_LIBDIR OUTPUT_STRIP_TRAILING_WHITESPACE )
set( LLVM_SUPPORT_LIB "${LLVM_LIBDIR}/libLLVM.so" )

# fmt and spdlog must exist before the installed UraniteCore package is loaded:
# its exported target links them by name.
find_package( fmt QUIET )
if( NOT fmt_FOUND )
    include( FetchContent )
    FetchContent_Declare( fmt GIT_REPOSITORY https://github.com/fmtlib/fmt.git GIT_TAG 11.0.2 )
    FetchContent_MakeAvailable( fmt )
endif()

find_package( spdlog QUIET )
if( NOT spdlog_FOUND )
    include( FetchContent )
    FetchContent_Declare( spdlog GIT_REPOSITORY https://github.com/gabime/spdlog.git GIT_TAG v1.14.1 )
    FetchContent_MakeAvailable( spdlog )
endif()

find_package( GTest QUIET )
if( NOT GTest_FOUND )
    include( FetchContent )
    FetchContent_Declare( googletest GIT_REPOSITORY https://github.com/google/googletest.git GIT_TAG v1.15.2 )
    FetchContent_MakeAvailable( googletest )
endif()

# Hard requirement: the installed compiler package provides the ABI this LSP
# links against. Never link an in-tree compiler build from a sibling directory.
find_package( UraniteCore 2026.11 REQUIRED )

# The grammar .so exports only tree_sitter_uranite; the runtime is a separate
# system library (tree-sitter 0.22, ABI 14).
find_library( TREE_SITTER_LIB NAMES tree-sitter REQUIRED )
find_library( TREE_SITTER_URANITE_LIB NAMES tree-sitter-uranite REQUIRED )
find_path( TREE_SITTER_INCLUDE_DIR NAMES tree_sitter/api.h REQUIRED )
find_path( TREE_SITTER_URANITE_INCLUDE_DIR NAMES tree_sitter/tree-sitter-uranite.h REQUIRED )

set( CMAKE_BUILD_RPATH "/usr/local/lib" )
set( CMAKE_INSTALL_RPATH "/usr/local/lib" )

find_package( Python3 COMPONENTS Interpreter REQUIRED )
set( GENERATED_QUERY_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/src/uranite-lsp/generated/query-sources.hpp" )
add_custom_command(
    OUTPUT "${GENERATED_QUERY_HEADER}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_SOURCE_DIR}/src/uranite-lsp/generated"
    COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed-queries.py"
        "${URANITE_TSITTER_DIR}/queries" "${GENERATED_QUERY_HEADER}"
    DEPENDS
        "${URANITE_TSITTER_DIR}/queries/highlights.scm"
        "${URANITE_TSITTER_DIR}/queries/folds.scm"
        "${URANITE_TSITTER_DIR}/queries/tags.scm"
        "${URANITE_TSITTER_DIR}/queries/locals.scm"
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed-queries.py"
    COMMENT "Embedding tree-sitter queries"
    VERBATIM
)
set_source_files_properties( "${GENERATED_QUERY_HEADER}" PROPERTIES GENERATED TRUE )

file( GLOB_RECURSE URANITE_LSP_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/uranite-lsp/*.cpp" )
file( GLOB URANITE_LSP_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/*.cpp" )

add_library( uranite-lsp-core STATIC ${URANITE_LSP_SOURCES} "${GENERATED_QUERY_HEADER}" )
target_compile_options( uranite-lsp-core PRIVATE
    ${LLVM_CXXFLAGS_LIST} -Wall -Wextra -Wswitch -Wno-unused-parameter
    -Werror=return-type -Werror=unused-variable -Werror=unused-function
    -Werror=unused-but-set-variable -O2 -fexceptions -g -DNDEBUG )
target_include_directories( uranite-lsp-core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/generated>
        $<BUILD_INTERFACE:/usr/local/include>
        $<BUILD_INTERFACE:${LLVM_INCLUDEDIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
        ${TREE_SITTER_INCLUDE_DIR}
        ${TREE_SITTER_URANITE_INCLUDE_DIR} )
target_link_libraries( uranite-lsp-core
    PUBLIC  uranite::uranite-core
    PRIVATE ${TREE_SITTER_LIB} ${TREE_SITTER_URANITE_LIB}
            ${LLVM_SUPPORT_LIB} fmt::fmt spdlog::spdlog )

add_executable( uranite-lsp src/uranite-lsp.cpp )
target_link_libraries( uranite-lsp PRIVATE uranite-lsp-core )

if( URANITE_LSP_TEST_SOURCES )
    add_executable( uranite-lsp-tests ${URANITE_LSP_TEST_SOURCES} )
    target_compile_definitions( uranite-lsp-tests PRIVATE
        URANITE_TEST_STDLIBS="${CMAKE_CURRENT_SOURCE_DIR}/../uranite/stdlibs"
        URANITE_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/data" )
    target_link_libraries( uranite-lsp-tests PRIVATE uranite-lsp-core
                           GTest::GTest GTest::Main pthread )
    include( GoogleTest )
    gtest_discover_tests( uranite-lsp-tests )
endif()

install( TARGETS uranite-lsp uranite-lsp-core
    EXPORT UraniteLSPTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} )
install( EXPORT UraniteLSPTargets
    FILE UraniteLSPTargets.cmake
    NAMESPACE uranite::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/UraniteLSP )
