#!/usr/bin/env bash
# Builds both apps in the release configuration and writes their SBOMs
# (SPDX) to sbom/<app>/. Needs a complete west workspace, see docs/setup.md.
set -euo pipefail
cd "$(dirname "$0")"

# <app dir> <board> <build dir>
build_sbom() {
	rm -rf "$3"
	# west spdx needs CMake's file API, enabled before the first build
	west spdx --init -d "$3"
	west build -b "$2" -d "$3" "$1" -- -DFILE_SUFFIX=release -DCONFIG_BUILD_OUTPUT_META=y
	west spdx -d "$3"
	mkdir -p "sbom/$1"
	cp "$3"/spdx/*.spdx "sbom/$1/"
	echo "SBOM for $1: sbom/$1/"
}

build_sbom gateway xiao_esp32s3/esp32s3/procpu build/gateway-sbom
build_sbom sensor-node m5stack_fire/esp32/procpu build/node-sbom
