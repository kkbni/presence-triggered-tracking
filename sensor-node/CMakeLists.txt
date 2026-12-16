cmake_minimum_required(VERSION 3.20.0)

# merged into both builds - FILE_SUFFIX only swaps prj.conf for prj_release.conf
set(EXTRA_CONF_FILE common.conf)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sensor_node)

target_sources(app PRIVATE
	src/main.c
	src/mqtt_node.c
	src/pir.c
	src/tof.c
	src/rate_sm.c
)
