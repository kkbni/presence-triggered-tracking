# SPDX-License-Identifier: GPL-3.0-or-later
#
# Links wolfMQTT (GPL-3.0-or-later) for the MQTT broker, which makes the
# gateway firmware GPL as a whole.

cmake_minimum_required(VERSION 3.20.0)

# wolfMQTT isn't a west module in this workspace - it's fetched into
# deps/ (git-ignored) and added as an extra Zephyr module.
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/deps/wolfmqtt)
  message(FATAL_ERROR "wolfMQTT missing - run in gateway/:\n"
    "  git clone --branch v2.2.0 https://github.com/wolfSSL/wolfMQTT.git deps/wolfmqtt")
endif()
list(APPEND ZEPHYR_EXTRA_MODULES ${CMAKE_CURRENT_SOURCE_DIR}/deps/wolfmqtt)

# merged into both builds - FILE_SUFFIX only swaps prj.conf for prj_release.conf
set(EXTRA_CONF_FILE common.conf)

# boards/<board>.overlay is picked up automatically for whichever board
# is built (XIAO ESP32S3 = the real gateway, FIRE = fallback)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(gateway)

zephyr_compile_definitions(WOLFMQTT_USER_SETTINGS)

target_sources(app PRIVATE
	src/main.c
	src/wifi.c
	src/broker_net.c
	src/local_client.c
	src/control.c
	src/client_net.c
	src/uplink.c
	src/led.c
)
target_include_directories(app PRIVATE src)
