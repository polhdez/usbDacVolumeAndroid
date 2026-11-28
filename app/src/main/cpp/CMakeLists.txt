cmake_minimum_required(VERSION 3.22.1)
project("dacvolume")

# libusb (git submodule), built statically for its Linux usbfs backend.
set(LIBUSB_DIR ${CMAKE_SOURCE_DIR}/libusb)
add_library(usb STATIC
        ${LIBUSB_DIR}/libusb/core.c
        ${LIBUSB_DIR}/libusb/descriptor.c
        ${LIBUSB_DIR}/libusb/hotplug.c
        ${LIBUSB_DIR}/libusb/io.c
        ${LIBUSB_DIR}/libusb/sync.c
        ${LIBUSB_DIR}/libusb/strerror.c
        ${LIBUSB_DIR}/libusb/os/linux_usbfs.c
        ${LIBUSB_DIR}/libusb/os/events_posix.c
        ${LIBUSB_DIR}/libusb/os/threads_posix.c
        ${LIBUSB_DIR}/libusb/os/linux_netlink.c)
target_include_directories(usb PUBLIC
        ${LIBUSB_DIR}/android
        ${LIBUSB_DIR}/libusb
        ${LIBUSB_DIR}/libusb/os)

add_library(dacvolume SHARED dac_volume.cpp)
target_link_libraries(dacvolume usb log)
