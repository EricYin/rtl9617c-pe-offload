# SPDX-License-Identifier: GPL-2.0-only
# Reproducible bare-metal MIPS32 (Taroko) build for RTL9617C PE firmware.

CLANG        ?= $(shell for c in clang-18 clang-19 clang-17 clang; do command -v $$c 2>/dev/null && break; done)
LLD          ?= $(shell for c in ld.lld-18 ld.lld-19 ld.lld-17 ld.lld; do command -v $$c 2>/dev/null && break; done)
LLVM_OBJCOPY ?= $(shell for c in llvm-objcopy-18 llvm-objcopy-19 llvm-objcopy-17 llvm-objcopy; do command -v $$c 2>/dev/null && break; done)
LLVM_OBJDUMP ?= $(shell for c in llvm-objdump-18 llvm-objdump-19 llvm-objdump-17 llvm-objdump; do command -v $$c 2>/dev/null && break; done)

ifeq ($(CLANG),)
$(error clang is required to compile rtl9617c pe-offload.bin from source)
endif
ifeq ($(LLD),)
$(error ld.lld is required to link rtl9617c pe-offload.bin from source)
endif
ifeq ($(LLVM_OBJCOPY),)
$(error llvm-objcopy is required to build rtl9617c pe-offload.bin from source)
endif
ifeq ($(LLVM_OBJDUMP),)
$(error llvm-objdump is required to validate Taroko MIPS-I ISA compatibility)
endif
ABI_INC      := ../kmod/include/linux/soc/realtek

CFLAGS := --target=mipsel-unknown-none-elf -march=mips1 -mabi=32 \
          -msoft-float -mno-abicalls -fno-pic -G0 -Oz \
          -mno-check-zero-division \
          -ffreestanding -fno-builtin -fno-stack-protector \
          -I$(ABI_INC) \
          -Wall -Wextra -Werror

ASFLAGS := --target=mipsel-unknown-none-elf -march=mips1 -mabi=32 \
           -msoft-float -mno-abicalls -fno-pic

TARGET_BIN := pe-offload.bin
TARGET_ELF := pe-offload.elf

all: $(TARGET_BIN)

pe-entry.o: pe-entry.S
	$(CLANG) $(ASFLAGS) -c $< -o $@

pe-main.o: pe-main.c $(ABI_INC)/rtl9617c-pe-abi.h
	$(CLANG) $(CFLAGS) -c $< -o $@

$(TARGET_ELF): pe-entry.o pe-main.o pe.ld
	$(LLD) -T pe.ld --gc-sections -o $@ pe-entry.o pe-main.o

$(TARGET_BIN): $(TARGET_ELF)
	@if $(LLVM_OBJDUMP) -d $< | grep -qE "\b(mul|movn|movz|lwl|lwr|swl|swr|ll|sc|clz|clo|seb|seh|teq|tne|tlt|tltu|tge|tgeu)\b"; then \
		echo "ERROR: non-Taroko MIPS-I instruction emitted!"; \
		$(LLVM_OBJDUMP) -d $< | grep -E "\b(mul|movn|movz|lwl|lwr|swl|swr|ll|sc|clz|clo|seb|seh|teq|tne|tlt|tltu|tge|tgeu)\b"; \
		exit 1; \
	fi
	$(LLVM_OBJCOPY) -O binary $< $@
	@sz=$$(stat -c%s $@); echo "Built $@ ($${sz} bytes, max 32768 IMEM)"; \
		test "$${sz}" -gt 0 -a "$${sz}" -le 32768

disasm: $(TARGET_ELF)
	$(LLVM_OBJDUMP) -d $<

clean:
	rm -f pe-entry.o pe-main.o $(TARGET_ELF) $(TARGET_BIN)

.PHONY: all disasm clean
