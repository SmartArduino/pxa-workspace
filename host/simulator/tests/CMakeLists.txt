cmake_minimum_required(VERSION 3.20)
project(pxa_simulator_host_smoke LANGUAGES C)
include(CTest)

get_filename_component(workspace "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(PXA_TEST_SDK_ROOT "${workspace}" CACHE PATH "Workspace or extracted PXA Host SDK")
set(system "${PXA_TEST_SDK_ROOT}/deps/pxa-system")
set(simulator_module "${PXA_TEST_SDK_ROOT}/host/simulator/PxaSimulatorHost.cmake")
if(NOT EXISTS "${simulator_module}")
    message(FATAL_ERROR "PXA_TEST_SDK_ROOT must contain ${simulator_module}")
endif()
if(EXISTS "${PXA_TEST_SDK_ROOT}/host-sdk.json")
    # Use the SDK verifier and overlay builder instead of checking a Git pin.
    set(PXA_HOST_SDK_ROOT "${PXA_TEST_SDK_ROOT}")
endif()
set(PXA_TEST_LVGL_SOURCE "" CACHE PATH "Local LVGL 9.6 source directory")
set(PXA_TEST_NATIVE_RUNTIME "" CACHE PATH "Audited Linux DevKit runtime library directory")
set(PXA_TEST_SDL2_INCLUDE_DIR "" CACHE PATH "Directory containing SDL.h")
set(PXA_TEST_CURL_INCLUDE_DIR "" CACHE PATH "Directory containing curl/curl.h")
set(PXA_TEST_OPENSSL_INCLUDE_DIR "" CACHE PATH "Directory containing matching OpenSSL 3 headers")
foreach(argument IN ITEMS PXA_TEST_LVGL_SOURCE PXA_TEST_NATIVE_RUNTIME
        PXA_TEST_SDL2_INCLUDE_DIR PXA_TEST_CURL_INCLUDE_DIR PXA_TEST_OPENSSL_INCLUDE_DIR)
    if(NOT IS_DIRECTORY "${${argument}}")
        message(FATAL_ERROR "${argument} must point to a local directory")
    endif()
endforeach()
foreach(library IN ITEMS libSDL2-2.0.so.0 libcurl.so.4 liblz4.so.1
        libcrypto.so.3 libssl.so.3)
    if(NOT EXISTS "${PXA_TEST_NATIVE_RUNTIME}/${library}")
        message(FATAL_ERROR "The audited DevKit runtime is missing ${library}")
    endif()
endforeach()

add_library(SDL2::SDL2 SHARED IMPORTED)
set_target_properties(SDL2::SDL2 PROPERTIES
    IMPORTED_LOCATION "${PXA_TEST_NATIVE_RUNTIME}/libSDL2-2.0.so.0"
    INTERFACE_INCLUDE_DIRECTORIES "${PXA_TEST_SDL2_INCLUDE_DIR}")
add_library(CURL::libcurl SHARED IMPORTED)
set_target_properties(CURL::libcurl PROPERTIES
    IMPORTED_LOCATION "${PXA_TEST_NATIVE_RUNTIME}/libcurl.so.4"
    INTERFACE_INCLUDE_DIRECTORIES "${PXA_TEST_CURL_INCLUDE_DIR}")

set(PXSYS_LVGL_SOURCE_DIR "${PXA_TEST_LVGL_SOURCE}" CACHE PATH "" FORCE)
include("${system}/cmake/PxaDesktopLvgl.cmake")
pxsys_prepare_desktop_lvgl("${CMAKE_CURRENT_LIST_DIR}/fixture")
include("${system}/cmake/PxaLicensePolicy.cmake")
pxa_restrict_lvgl(lvgl)
target_include_directories(lvgl PUBLIC "${CMAKE_CURRENT_LIST_DIR}/fixture")

set(PXA_BUILD_ADAPTERS ON CACHE BOOL "" FORCE)
set(PXA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(PXA_LVGL_TARGET lvgl CACHE STRING "" FORCE)
set(PXA_LZ4_LIBRARY "${PXA_TEST_NATIVE_RUNTIME}/liblz4.so.1" CACHE FILEPATH "" FORCE)
set(OPENSSL_INCLUDE_DIR "${PXA_TEST_OPENSSL_INCLUDE_DIR}" CACHE PATH "" FORCE)
set(OPENSSL_CRYPTO_LIBRARY "${PXA_TEST_NATIVE_RUNTIME}/libcrypto.so.3" CACHE FILEPATH "" FORCE)
set(OPENSSL_SSL_LIBRARY "${PXA_TEST_NATIVE_RUNTIME}/libssl.so.3" CACHE FILEPATH "" FORCE)
find_package(OpenSSL 3...<4 REQUIRED)
add_subdirectory("${system}/libpxa" libpxa EXCLUDE_FROM_ALL)

add_library(simulator_fixture STATIC fixture/app_pages.c)
target_include_directories(simulator_fixture PUBLIC fixture)
target_link_libraries(simulator_fixture PUBLIC lvgl)
add_library(simulator_fonts INTERFACE)
target_include_directories(simulator_fonts INTERFACE fixture)
target_link_libraries(simulator_fonts INTERFACE lvgl)

set(test_root "${CMAKE_CURRENT_BINARY_DIR}/smoke state")
set(PXA_TEST_SIGNED_BUILTINS_DIR "" CACHE PATH "Directory containing one prepared signed UI Guest")
set(PXA_TEST_SIGNED_PUBLISHER_KEY "" CACHE FILEPATH "Public DER matching the signed Guest")
set(PXA_TEST_SIGNED_APP_ID "" CACHE STRING "Signed UI Guest App ID")
if(PXA_TEST_SIGNED_BUILTINS_DIR OR PXA_TEST_SIGNED_PUBLISHER_KEY OR PXA_TEST_SIGNED_APP_ID)
    if(NOT IS_DIRECTORY "${PXA_TEST_SIGNED_BUILTINS_DIR}" OR
       NOT EXISTS "${PXA_TEST_SIGNED_PUBLISHER_KEY}" OR
       NOT PXA_TEST_SIGNED_APP_ID)
        message(FATAL_ERROR "Provide the signed Guest catalog, public DER and App ID together")
    endif()
    set(test_root "${CMAKE_CURRENT_BINARY_DIR}/signed guest state")
    set(test_builtins "${PXA_TEST_SIGNED_BUILTINS_DIR}")
    set(test_publisher "${PXA_TEST_SIGNED_PUBLISHER_KEY}")
    set(test_name pxa_simulator_host_signed_guest)
    set(test_args --signed-app "${PXA_TEST_SIGNED_APP_ID}")
else()
    set(test_builtins "${test_root}/built-ins")
    set(test_publisher "${test_root}/publisher.der")
    set(test_name pxa_simulator_host_smoke)
    file(MAKE_DIRECTORY "${test_builtins}")
    set(test_args "${test_publisher}")
endif()
include("${simulator_module}")
pxa_add_simulator_host(
    APP_PAGES_TARGET simulator_fixture
    FONT_TARGET simulator_fonts
    LVGL_TARGET lvgl
    LVGL_SOURCE_DIR "${PXA_TEST_LVGL_SOURCE}"
    SDL2_TARGET SDL2::SDL2
    CURL_TARGET CURL::libcurl
    BUILTINS_DIR "${test_builtins}"
    INBOX_DIR "${test_root}/inbox"
    STATE_DIR "${test_root}/state"
    PUBLISHER_KEY "${test_publisher}")

add_executable(simulator_host_smoke smoke.c)
target_link_libraries(simulator_host_smoke PRIVATE pxa::simulator_host)
target_link_options(simulator_host_smoke PRIVATE "-Wl,-rpath-link,${PXA_TEST_NATIVE_RUNTIME}")
add_test(NAME ${test_name} COMMAND simulator_host_smoke ${test_args})
set_tests_properties(${test_name} PROPERTIES
    ENVIRONMENT "LD_LIBRARY_PATH=${PXA_TEST_NATIVE_RUNTIME};SDL_VIDEODRIVER=dummy;SDL_AUDIODRIVER=dummy"
    TIMEOUT 20)
