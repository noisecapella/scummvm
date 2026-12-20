MODULE := engines/startrek

MODULE_OBJS = \
	metaengine.o \
	startrek.o \
	stjr86.o \
	stjr86jit.o \
	stjr86kern.o \
	stjr86vga.o \
	stjr86kbd.o \
	stjr86pit.o \
	stjr86emu.o \
	stjr86engine.o



# This module can be built as a plugin
ifeq ($(ENABLE_STARTREK), DYNAMIC_PLUGIN)
PLUGIN := 1
endif

# Include common rules
include $(srcdir)/rules.mk

# Detection objects
DETECT_OBJS += $(MODULE)/detection.o
