# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_XPON) += xpon.o

xpon-y := \
	core.o \
	netdev.o \
	optical.o \
	config.o \
	status.o \
	transport.o \
	endpoint.o \
	rule.o \
	match.o \
	vlan.o \
	mapping.o \
	uni.o \
	leds.o \
	genl.o \
	sysfs.o \
	ploam/msg.o \
	ploam/fsm.o

xpon-$(CONFIG_XPON_OMCI) += \
	omci/core.o \
	omci/classes.o \
	omci/mib.o \
	omci/profiles.o

xpon-$(CONFIG_XPON_OAM) += \
	oam/core.o \
	oam/ctc.o

obj-$(CONFIG_XPON_DIAG) += xpon-diag.o
xpon-diag-y := diag.o
