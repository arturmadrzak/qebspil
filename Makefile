# SPDX-License-Identifier: GPL-2.0-only
# Based on external/gnu-efi/apps/Makefile

ARCH 		:= aarch64
CROSS_COMPILE 	:=

SRCDIR		:= $(CURDIR)
OUTDIR		:= $(CURDIR)/out

GNUEFI_DIR	:= $(SRCDIR)/external/gnu-efi
GNUEFI_OUT	:= $(GNUEFI_DIR)/$(ARCH)

LIBFDT_DIR	:= external/dtc/libfdt

export TOPDIR	?= $(GNUEFI_DIR)
include $(GNUEFI_DIR)/Make.defaults

CRTOBJS		= $(OBJDIR)/gnuefi/crt0-efi-$(ARCH).o
LDSCRIPT	= $(GNUEFI_DIR)/gnuefi/elf_$(ARCH)_efi.lds

EFI_LDFLAGS	+= -L$(GNUEFI_OUT)/lib -L$(GNUEFI_OUT)/gnuefi $(CRTOBJS)
EFI_LIBS	+= -T $(LDSCRIPT)

EFI_LDFLAGS	+= -pie -Bsymbolic -gc-sections

EFI_CFLAGS      += -fPIE -ffunction-sections -fdata-sections
EFI_LDFLAGS     += --no-dynamic-linker

EFI_LIBS	+= -lefi -lgnuefi

FORMAT		:= -O efi-bsdrv-$(ARCH)

QEBSPIL_ALWAYS_START	?= 0
EFI_CFLAGS		+= -DQEBSPIL_ALWAYS_START=$(QEBSPIL_ALWAYS_START)

QEBSPIL_ADSP_SSR_ACK	?= 0
EFI_CFLAGS		+= -DQEBSPIL_ADSP_SSR_ACK=$(QEBSPIL_ADSP_SSR_ACK)

QEBSPIL_WAIT_SMP2P	?= 1
QEBSPIL_WAIT_MS		?= 10000
QEBSPIL_CAPTURE_MS	?= 10000
EFI_CFLAGS		+= -DQEBSPIL_WAIT_SMP2P=$(QEBSPIL_WAIT_SMP2P)
EFI_CFLAGS		+= -DQEBSPIL_WAIT_MS=$(QEBSPIL_WAIT_MS)
EFI_CFLAGS		+= -DQEBSPIL_CAPTURE_MS=$(QEBSPIL_CAPTURE_MS)

QEBSPIL_OBJS := \
	src/dtb.o \
	src/event.o \
	src/fw.o \
	src/main.o \
	src/pil.o \
	src/pil-types.o \
	src/scm.o \
	src/smp2p.o \
	src/external/cache.o \
	src/external/libc.o \
	src/external/lkfdt.o \

.PHONY: all
all: $(OUTDIR)/qebspilaa64.efi

include $(CURDIR)/$(LIBFDT_DIR)/Makefile.libfdt
QEBSPIL_OBJS += $(addprefix $(LIBFDT_DIR)/,$(LIBFDT_OBJS))
INCDIR += -I$(CURDIR)/$(LIBFDT_DIR)
EFI_CFLAGS += -D_POSIX_C_SOURCE=200809L
$(OUTDIR)/$(LIBFDT_DIR)/%.o: CFLAGS := $(CFLAGS) -Wno-unused-parameter

include $(GNUEFI_DIR)/Make.rules

$(CRTOBJS):
	@$(MAKE) -C$(GNUEFI_DIR) CROSS_COMPILE=$(CROSS_COMPILE) \
		CFLAGS="$(USER_CFLAGS) -ffunction-sections -fdata-sections" \
		lib gnuefi

$(OUTDIR)/%.o: %.c
	@$(ECHO) "  CC       $(subst $(OUTDIR)/,,$@)"
	@mkdir -p $(dir $@)
	$(HIDE)$(CC) $(INCDIR) $(CFLAGS) -c $< -o $@

$(OUTDIR)/qebspilaa64.so: $(addprefix $(OUTDIR)/,$(QEBSPIL_OBJS)) | $(CRTOBJS)
	@$(ECHO) "  LD       $(notdir $@)"
	$(HIDE)$(LD) $(LDFLAGS) $^ -o $@ $(EFI_LIBS)

.PHONY: clean
clean:
	rm -rf $(OUTDIR)
	$(MAKE) -C$(GNUEFI_DIR) ARCH=$(ARCH) clean
