# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.28.0)

find_package(Zephyr COMPONENTS unittest REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(udc_dwc2)

target_include_directories(testbinary PRIVATE
	${ZEPHYR_BASE}/drivers/usb/udc
	${ZEPHYR_BASE}/drivers/usb/common
)
target_sources(testbinary PRIVATE main.c)
