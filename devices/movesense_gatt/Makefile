ROOT_DIR:=$(shell dirname $(realpath $(firstword $(MAKEFILE_LIST))))
build ?= Release
device ?= SS2_NAND
BUILD_DIR:=${ROOT_DIR}/build_${device}_${build}
APP_VERSION:=$(shell sed -n 's/.*APPINFO_VERSION("\([0-9.]*\)").*/\1/p' ${ROOT_DIR}/src/App.cpp | tr -d '.')
LIB_VERSION:=$(shell sed -n 's/^## Version \([0-9.]*\)\..*/\1/p' ${ROOT_DIR}/movesense-device-lib/CHANGES.md | head -n 1 | tr -d '.')
DEVICE_NAME:=$(if $(filter SS2_NAND,$(device)),FLASH,MD)
VERSIONED_DFU:=${BUILD_DIR}/iFCH-${APP_VERSION}-${LIB_VERSION}_${DEVICE_NAME}_wb.zip

.DEFAULT_GOAL := help

dist: compile
	docker run --rm -w /movesense/build_${device}_${build}/ -v ${ROOT_DIR}:/movesense:Z movesense/sensor-build-env:2.2 ninja dfupkg
	@test -n "${APP_VERSION}" || { echo "Application version not found in src/App.cpp"; exit 1; }
	@test -n "${LIB_VERSION}" || { echo "Movesense library version not found in movesense-device-lib/CHANGES.md"; exit 1; }
	@test -f "${BUILD_DIR}/Movesense_dfu_w_bootloader.zip" || { echo "DFU package not found"; exit 1; }
	@cp "${BUILD_DIR}/Movesense_dfu_w_bootloader.zip" "${VERSIONED_DFU}"
	@echo "Versioned DFU package: ${VERSIONED_DFU}"


compile: config
	docker run --rm -w /movesense/build_${device}_${build}/ -v ${ROOT_DIR}:/movesense:Z movesense/sensor-build-env:2.2 ninja

# In order to run this target, you need to have nrfjprog and jlink installed
# https://www.nordicsemi.com/Products/Development-tools/nRF-Command-Line-Tools/Download?lang=en#infotabs
# https://www.segger.com/downloads/jlink
# You might need to check that you have sufficient permissions
# To check that JLink is working, run JLinkRTTViewer, and use the following settings:
#  Connection: USB
#  Device: NRF52832_XXAA
#  Interface: SWD - Speed: 4000 kHz
#  RTT Control Block: auto
# If working, you will nog get any errors when connecting
flash: compile
	-docker run --rm -w /movesense/build_${device}_${build}/ -v ${ROOT_DIR}:/movesense:Z movesense/sensor-build-env:2.2 ninja Movesense_combined.hex
	nrfjprog -f nrf52 --sectoranduicrerase --program build_${device}_${build}/Movesense_combined.hex --verify --reset
	
config:
	mkdir -p ${BUILD_DIR}/

	docker run --rm -w /movesense/build_${device}_${build}/ -v ${ROOT_DIR}:/movesense:Z movesense/sensor-build-env:2.2 cmake -G "Ninja" -DCMAKE_TOOLCHAIN_FILE=../movesense-device-lib/MovesenseCoreLib/toolchain/gcc-nrf52.cmake -DMOVESENSE_CORE_LIBRARY=../movesense-device-lib/MovesenseCoreLib ../ -DCMAKE_BUILD_TYPE=${build} -DHWCONFIG=${device} ../src


clean:
	docker run --rm -w /movesense -v ${ROOT_DIR}:/movesense:Z movesense/sensor-build-env:2.2 rm -rf build_*/


help:
	@echo "Usage:"
	@echo "  make help                                  # Show this help message"
	@echo "  make dist build=Release device=SS2_NAND    # Build and create DFU package"
	@echo "      build can be Release or Debug (default: Release)"
	@echo "      device can be SS2 or SS2_NAND (default: SS2_NAND)"
	@echo "      dist also creates a versioned iFCH DFU package"
	@echo "  make flash (takes same arguments as dist)  # Flash the device (requires nrfjprog and jlink installed)"
	@echo "  make clean                                 # Clean build directory"
	
