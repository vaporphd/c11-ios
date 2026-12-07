cmake_minimum_required(VERSION 3.20)
project(c11_ios VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

add_library(c11_ios STATIC
    src/api.c
    src/usbmuxd.c
    src/lockdown.c
    src/h2.c
    src/xpc.c
    src/xpc_writer.c
    src/rsd.c
    src/tls_lockdown.c
    src/apps.c
    src/afc.c
    src/remotepairing.c
    src/tunnel.c
    src/coredevice.c
    src/bplist.c
    src/dtx.c
    src/ax.c
    src/axp.c
    src/process.c
    src/syslog.c
    src/crash.c
    src/service.c
    src/service_stream.c
    src/screenshot.c
    src/hid.c
    src/json.c
    src/rtp.c
    src/ipv6.c
    src/ustun.c
    src/screen.c
    src/control.c
)
target_include_directories(c11_ios
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_options(c11_ios PRIVATE -Wall -Wextra -Wpedantic -fblocks)
find_library(COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
find_library(SECURITY_FRAMEWORK Security REQUIRED)
target_link_libraries(c11_ios PUBLIC ${COREFOUNDATION_FRAMEWORK} ${SECURITY_FRAMEWORK})

add_executable(c11-ios-list tools/list.c)
target_link_libraries(c11-ios-list PRIVATE c11_ios)

add_executable(c11-ios-info tools/info.c)

add_executable(c11-ios-ustun tools/ustun.c)
target_link_libraries(c11-ios-ustun PRIVATE c11_ios)

add_executable(c11-ios-screen tools/screen.c)
target_link_libraries(c11-ios-screen PRIVATE c11_ios)
target_link_libraries(c11-ios-info PRIVATE c11_ios)

# WebRTC publisher: an optional Objective-C++ library on top of the prebuilt
# macOS WebRTC framework (scripts/fetch-webrtc.sh). The core library stays
# dependency-free.
set(C11_IOS_WEBRTC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/webrtc" CACHE PATH
    "Directory containing WebRTC.framework")
if(EXISTS "${C11_IOS_WEBRTC_DIR}/WebRTC.framework")
    enable_language(OBJCXX)
    add_library(c11_publisher STATIC
        src/publisher/publisher.mm
    )
    target_include_directories(c11_publisher PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(c11_publisher PRIVATE -fobjc-arc -Wall -Wextra "-F${C11_IOS_WEBRTC_DIR}")
    set_target_properties(c11_publisher PROPERTIES
        OSX_DEPLOYMENT_TARGET "11.0"
    )
    target_link_options(c11_publisher PUBLIC
        "-F${C11_IOS_WEBRTC_DIR}"
        "-Wl,-rpath,${C11_IOS_WEBRTC_DIR}"
    )
    target_link_libraries(c11_publisher PUBLIC
        "-framework WebRTC"
        "-framework Foundation"
        "-framework AVFoundation"
        "-framework VideoToolbox"
        "-framework CoreMedia"
        "-framework CoreVideo"
    )
    install(TARGETS c11_publisher ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(FILES include/c11_publisher.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

    add_executable(c11-ios-publisher tools/publisher.c)
    target_link_libraries(c11-ios-publisher PRIVATE c11_publisher)

    # The device process: Control API + screen stream + publisher in one binary.
    add_executable(c11-ios-device tools/device.c)
    target_include_directories(c11-ios-device PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(c11-ios-device PRIVATE c11_publisher c11_ios)

    add_executable(c11-publisher-test tests/publisher_test.c)
    target_link_libraries(c11-publisher-test PRIVATE c11_publisher)
    add_test(NAME publisher COMMAND c11-publisher-test)
endif()

enable_testing()
add_executable(c11-ios-test tests/abi_test.c)
target_link_libraries(c11-ios-test PRIVATE c11_ios)
add_test(NAME abi COMMAND c11-ios-test)

include(GNUInstallDirs)
install(TARGETS c11_ios ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES include/c11_ios.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

add_executable(c11-ios-discover tools/discover.c)
target_link_libraries(c11-ios-discover PRIVATE c11_ios)

add_executable(c11-ios-rsd-probe tools/rsd_probe.c)

add_executable(c11-ios-rsd tools/rsd.c)
target_include_directories(c11-ios-rsd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-rsd PRIVATE c11_ios)

add_executable(c11-ios-h2-test tests/h2_test.c src/h2.c)
target_include_directories(c11-ios-h2-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-h2-test PRIVATE c11_ios)
add_test(NAME h2 COMMAND c11-ios-h2-test)

add_executable(c11-ios-xpc-test tests/xpc_test.c src/xpc.c)
target_include_directories(c11-ios-xpc-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME xpc COMMAND c11-ios-xpc-test)

add_executable(c11-ios-bplist-test tests/bplist_test.c src/bplist.c)
target_include_directories(c11-ios-bplist-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME bplist COMMAND c11-ios-bplist-test)

add_executable(c11-ios-xpc-writer-test tests/xpc_writer_test.c src/xpc_writer.c)
target_include_directories(c11-ios-xpc-writer-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME xpc-writer COMMAND c11-ios-xpc-writer-test)

add_executable(c11-ios-rsd-test tests/rsd_test.c src/rsd.c src/h2.c src/xpc.c src/xpc_writer.c)
target_include_directories(c11-ios-rsd-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
add_test(NAME rsd COMMAND c11-ios-rsd-test)

add_executable(c11-ios-launch tools/launch.c)
target_include_directories(c11-ios-launch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-launch PRIVATE c11_ios)

add_executable(c11-ios-crash tools/crash.c)
target_include_directories(c11-ios-crash PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-crash PRIVATE c11_ios)

add_executable(c11-ios-syslog tools/syslog.c)
target_include_directories(c11-ios-syslog PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-syslog PRIVATE c11_ios)

add_executable(c11-ios-axp tools/axp.c)
target_include_directories(c11-ios-axp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-axp PRIVATE c11_ios)

add_executable(c11-ios-axp-test tests/axp_test.c)
target_include_directories(c11-ios-axp-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-axp-test PRIVATE c11_ios)
add_test(NAME axp COMMAND c11-ios-axp-test)

add_executable(c11-ios-hid-test tests/hid_test.c)
target_include_directories(c11-ios-hid-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-hid-test PRIVATE c11_ios)
add_test(NAME hid COMMAND c11-ios-hid-test)

add_executable(c11-ios-json-test tests/json_test.c)
target_include_directories(c11-ios-json-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-json-test PRIVATE c11_ios)
add_test(NAME json COMMAND c11-ios-json-test)

add_executable(c11-ios-rtp-test tests/rtp_test.c)
target_link_libraries(c11-ios-rtp-test PRIVATE c11_ios)
add_test(NAME rtp COMMAND c11-ios-rtp-test)

add_executable(c11-ios-screen-test tests/screen_test.c)
target_include_directories(c11-ios-screen-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-screen-test PRIVATE c11_ios)
add_test(NAME screen COMMAND c11-ios-screen-test)

add_executable(c11-ios-ustun-test tests/ustun_test.c)
target_include_directories(c11-ios-ustun-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-ustun-test PRIVATE c11_ios)
add_test(NAME ustun COMMAND c11-ios-ustun-test)

add_executable(c11-ios-ipv6-test tests/ipv6_test.c)
target_include_directories(c11-ios-ipv6-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-ipv6-test PRIVATE c11_ios)
add_test(NAME ipv6 COMMAND c11-ios-ipv6-test)

add_executable(c11-ios-control-test tests/control_test.c)
target_include_directories(c11-ios-control-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-control-test PRIVATE c11_ios)
add_test(NAME control COMMAND c11-ios-control-test)

add_executable(c11-ios-ax tools/ax.c)
target_include_directories(c11-ios-ax PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-ax PRIVATE c11_ios)

add_executable(c11-ios-dtx tools/dtx.c)
target_include_directories(c11-ios-dtx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-dtx PRIVATE c11_ios)

add_executable(c11-ios-processes tools/processes.c)
target_include_directories(c11-ios-processes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-processes PRIVATE c11_ios)

add_executable(c11-ios-screenshot tools/screenshot.c)
target_include_directories(c11-ios-screenshot PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-screenshot PRIVATE c11_ios)

add_executable(c11-ios-rotate tools/rotate.c)
target_include_directories(c11-ios-rotate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-rotate PRIVATE c11_ios)

add_executable(c11-ios-control tools/control.c)
target_link_libraries(c11-ios-control PRIVATE c11_ios)

add_executable(c11-ios-hid tools/hid.c)
target_include_directories(c11-ios-hid PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-hid PRIVATE c11_ios)

add_executable(c11-ios-apps tools/apps.c)
target_include_directories(c11-ios-apps PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-apps PRIVATE c11_ios)

add_executable(c11-ios-afc tools/afc.c)
target_include_directories(c11-ios-afc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(c11-ios-afc PRIVATE c11_ios)
