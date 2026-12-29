# SPDX-License-Identifier: GPL-2.0-or-later
#
# Copyright (C) 2026 theofficialgman
#
# VK_LAYER_SWITCHROOT_vkvideofix
#
#   CROSS_COMPILE    toolchain prefix, e.g. aarch64-linux-gnu-
#   VULKAN_HEADERS   include directory of Vulkan headers 1.4.317 or newer, if the system's are older
#   LAYERLIBDIR      where the library goes
#   LAYERJSONDIR     where the manifest goes
#   DESTDIR          staging root for installation

CROSS_COMPILE  ?=
VULKAN_HEADERS ?=
PREFIX         ?= /usr
LAYERLIBDIR    ?= $(PREFIX)/lib/aarch64-linux-gnu
LAYERJSONDIR   ?= /etc/vulkan/implicit_layer.d
INSTALL        ?= install

ifeq ($(origin CC),default)
CC := $(CROSS_COMPILE)gcc
endif

TARGET := libVkLayer_vkvideofix.so
JSON   := VkLayer_vkvideofix.json
SRC    := vkvideofix.c vp9_vulkan.c vp9.c
HDR    := vkvideofix.h vp9.h vp9_defaults.h nvdec_drv.h

CFLAGS ?= -O2 -Wall
LAYER_CFLAGS  := -fno-strict-aliasing -fPIC -fvisibility=hidden $(if $(VULKAN_HEADERS),-I$(VULKAN_HEADERS))
LAYER_LDFLAGS := -shared -Wl,-Bsymbolic -Wl,-z,defs

.PHONY: all clean install uninstall vp9-test

all: $(TARGET)

$(TARGET): $(SRC) $(HDR)
	$(CC) $(CFLAGS) $(LAYER_CFLAGS) $(SRC) -o $@ $(LAYER_LDFLAGS) $(LDFLAGS) -ldl -lpthread

# Runs on any computer, see vp9-test/README.md
vp9-test: vp9-test/vp9-test

vp9-test/vp9-test: vp9-test/vp9-test.c vp9.c $(HDR)
	$(CC) $(CFLAGS) -I. vp9-test/vp9-test.c vp9.c -o $@

# The manifest here names the library next to it, for testing; the installed one gets the full path
install: all
	$(INSTALL) -d $(DESTDIR)$(LAYERLIBDIR) $(DESTDIR)$(LAYERJSONDIR)
	$(INSTALL) -m 0644 $(TARGET) $(DESTDIR)$(LAYERLIBDIR)/$(TARGET)
	sed 's|"\./$(TARGET)"|"$(LAYERLIBDIR)/$(TARGET)"|' $(JSON) > $(DESTDIR)$(LAYERJSONDIR)/$(JSON)
	chmod 0644 $(DESTDIR)$(LAYERJSONDIR)/$(JSON)

uninstall:
	rm -f $(DESTDIR)$(LAYERLIBDIR)/$(TARGET) $(DESTDIR)$(LAYERJSONDIR)/$(JSON)

clean:
	rm -f $(TARGET) vp9-test/vp9-test
