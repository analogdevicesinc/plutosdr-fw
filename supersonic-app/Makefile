CXX      := g++
PKG_CONFIG ?= pkg-config
BUILD_DIR ?= build/native
PLUTOSDR_FW_DIR ?= $(abspath ..)
BUILDROOT_OUTPUT ?= $(PLUTOSDR_FW_DIR)/buildroot/output
ZYNQ_TOOLCHAIN_BIN ?= $(BUILDROOT_OUTPUT)/host/bin
ZYNQ_SYSROOT ?= $(BUILDROOT_OUTPUT)/host/arm-buildroot-linux-gnueabihf/sysroot
ZYNQ_CXX ?= $(ZYNQ_TOOLCHAIN_BIN)/arm-none-linux-gnueabihf-g++
ZYNQ_PKG_CONFIG ?= $(ZYNQ_TOOLCHAIN_BIN)/pkg-config
TARGET   := $(BUILD_DIR)/gnss_receiver

SRCS     := $(wildcard src/*.cpp)
OBJS     := $(patsubst src/%.cpp,$(BUILD_DIR)/%.o,$(SRCS))

CPPFLAGS = -Iinclude $(shell $(PKG_CONFIG) --cflags libiio)
CXXFLAGS := -std=c++17 -Wall -Wextra -Wpedantic
LDFLAGS  :=
LDLIBS   = $(shell $(PKG_CONFIG) --libs libiio)
TEST_TARGET := $(BUILD_DIR)/gps_l1ca_acquisition_test
TRACKING_TEST_TARGET := $(BUILD_DIR)/tracking_command_test

.PHONY: all native zynq clean test

all: $(TARGET)
native: all

zynq:
	PKG_CONFIG_SYSROOT_DIR=$(ZYNQ_SYSROOT) \
	PKG_CONFIG_LIBDIR=$(ZYNQ_SYSROOT)/usr/lib/pkgconfig \
	$(MAKE) BUILD_DIR=build/zynq CXX=$(ZYNQ_CXX) PKG_CONFIG=$(ZYNQ_PKG_CONFIG) all

$(TARGET): $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BUILD_DIR)/%.o: src/%.cpp
	mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c -o $@ $<

clean:
	rm -rf build

test: $(TEST_TARGET) $(TRACKING_TEST_TARGET)
	./$(TEST_TARGET)
	./$(TRACKING_TEST_TARGET)

$(TEST_TARGET): tests/gps_l1ca_acquisition_test.cpp src/gps_l1ca_acquisition.cpp include/gps_l1ca_acquisition.hpp
	mkdir -p $(dir $@)
	$(CXX) -Iinclude $(CXXFLAGS) -o $@ tests/gps_l1ca_acquisition_test.cpp src/gps_l1ca_acquisition.cpp

$(TRACKING_TEST_TARGET): tests/tracking_command_test.cpp src/tracking_command.cpp include/tracking_command.hpp include/gps_l1ca_acquisition.hpp
	mkdir -p $(dir $@)
	$(CXX) -Iinclude $(CXXFLAGS) -o $@ tests/tracking_command_test.cpp src/tracking_command.cpp src/gps_l1ca_acquisition.cpp
	