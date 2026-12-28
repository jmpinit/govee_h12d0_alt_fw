SDK_DIR ?= .deps/fr30xx-sdk/fr30xxc_sdk__202411
TOOLCHAIN ?= arm-none-eabi-
PYTHON ?= python3

CC = $(TOOLCHAIN)gcc
OBJCOPY = $(TOOLCHAIN)objcopy
OBJDUMP = $(TOOLCHAIN)objdump
SIZE = $(TOOLCHAIN)size

APP ?= lamp
ifneq ($(APP),lamp)
$(error This repository builds APP=lamp)
endif

RAM ?=
LAMP_FLASH_WRITE ?= $(if $(or $(RAM),$(filter ram,$(MAKECMDGOALS))),0,1)
RAM_BUILD = build/lamp-ram$(if $(filter 1,$(LAMP_FLASH_WRITE)),-persistent)
FLASH_BUILD = build/lamp$(if $(filter 0,$(LAMP_FLASH_WRITE)),-shadow)
BUILD ?= $(if $(RAM),$(RAM_BUILD),$(FLASH_BUILD))

DEVICE = $(SDK_DIR)/components/drivers/device/fr30xx
PERIPHERAL = $(SDK_DIR)/components/drivers/peripheral
BTDM = $(SDK_DIR)/examples/common/btdm
MODULES = $(SDK_DIR)/components/modules
GEN = $(BUILD)/generated
HEADER = $(GEN)/fr30xx.h
ELF = $(BUILD)/$(APP).elf

CPU_FLAGS = -mcpu=cortex-m33 -mthumb -mfpu=fpv5-sp-d16 -mfloat-abi=hard
CPPFLAGS += -I$(DEVICE) -I$(SDK_DIR)/components/drivers/cmsis \
           -I$(PERIPHERAL)/Inc -I$(MODULES)/common/include -I$(MODULES)/crc \
           -I$(BTDM) -Ifirmware -Ifirmware/core
CFLAGS += $(CPU_FLAGS) -std=gnu11 -Os -g3 -fsigned-char \
          -ffunction-sections -fdata-sections -MMD -MP
LDFLAGS += $(CPU_FLAGS) -nostartfiles --specs=nano.specs --specs=nosys.specs \
           -Wl,--gc-sections -Wl,--print-memory-usage -Wl,-Map,$(BUILD)/$(APP).map
LDLIBS = -lm

SDK_SOURCES = $(DEVICE)/system_fr30xx.c $(DEVICE)/trim_fr30xx.c \
              $(DEVICE)/gcc/syscalls.c $(DEVICE)/gcc/sysmem.c \
              $(PERIPHERAL)/Src/driver_gpio.c $(PERIPHERAL)/Src/driver_frspim.c \
              $(PERIPHERAL)/Src/driver_pmu.c $(PERIPHERAL)/Src/driver_uart.c \
              $(PERIPHERAL)/Src/driver_qspi.c $(PERIPHERAL)/Src/driver_flash.c \
              $(PERIPHERAL)/Src/driver_efuse.c $(PERIPHERAL)/Src/driver_pmu_iwdt.c \
              $(PERIPHERAL)/Src/driver_trng.c \
              $(MODULES)/common/src/co_util.c $(MODULES)/crc/crc32.c \
              $(BTDM)/SWD.c $(BTDM)/controller_code_revc.c
FW_SOURCES = firmware/lamp.c firmware/core/packet.c firmware/board.c firmware/led.c \
             firmware/btctl.c firmware/ble.c firmware/uart2.c firmware/fmt.c \
             firmware/startup_ram.c
CPPFLAGS += -DBTCTL_REVC_ONLY
C_SOURCES = $(FW_SOURCES) $(SDK_SOURCES)
OBJECTS = $(addprefix $(BUILD)/,$(notdir $(C_SOURCES:.c=.o)))

ifeq ($(strip $(RAM)),)
LINKER = firmware/flash_lamp.ld
CPPFLAGS += -DLAMP_SLOT_BOOT=1
OUTPUTS = $(ELF) $(BUILD)/lamp.bin $(BUILD)/lamp.hex $(BUILD)/lamp.lst $(BUILD)/lamp_slot_a_header.bin
else
LINKER = firmware/ram_lamp.ld
OUTPUTS = $(ELF) $(BUILD)/lamp.lst
endif

vpath %.c $(sort $(dir $(C_SOURCES)))

.PHONY: all setup setup-sdk clean ram test lua lua-push homeapp
all: $(OUTPUTS)
	$(SIZE) $(ELF)

ram:
	$(MAKE) RAM=1 APP=$(APP)

test: host
	$(PYTHON) -m unittest discover -s tools -p 'test_*.py'

# Lighting programs (lua/, docs/lua-programs.md) and the home web app
# (homeapp/, docs/home-app.md). LAMP= and PROGRAM= pass through to lua/Makefile.
lua:
	$(MAKE) -C lua test
lua-push:
	$(MAKE) -C lua push
homeapp:
	$(PYTHON) homeapp/server.py

setup:
	sh scripts/fetch_deps.sh

setup-sdk:
	sh scripts/fetch_fr30xx_sdk.sh

$(HEADER): scripts/prepare_fr30xx_build.py $(DEVICE)/fr30xx.h
	$(PYTHON) scripts/prepare_fr30xx_build.py "$(SDK_DIR)" "$(GEN)"

$(BUILD)/%.o: %.c $(HEADER) Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) -include "$(HEADER)" -c "$<" -o "$@"

# The SDK's sysmem.c uses newlib's caddr_t without including sys/types.h.
$(BUILD)/sysmem.o: CPPFLAGS += -include sys/types.h

$(ELF): $(OBJECTS) $(LINKER) $(HEADER) Makefile
	$(CC) $(LDFLAGS) -T "$(LINKER)" $(OBJECTS) $(LDLIBS) -o "$@"

$(BUILD)/$(APP).bin: $(ELF)
	$(OBJCOPY) -O binary "$<" "$@"

$(BUILD)/$(APP).hex: $(ELF)
	$(OBJCOPY) -O ihex "$<" "$@"

$(BUILD)/$(APP).lst: $(ELF)
	$(OBJDUMP) -d -S "$<" > "$@"

$(BUILD)/lamp_slot_a_header.bin: $(BUILD)/lamp.bin scripts/package_lamp_slot.py
	$(PYTHON) scripts/package_lamp_slot.py "$<" "$@"

clean:
	rm -rf build/lamp build/lamp-* build/host build/lua

-include $(OBJECTS:.o=.d)

# ---------------------------------------------------------------------------
# The lamp core (firmware/core/), shared by APP=lamp and the host simulator.
# Third-party sources come from scripts/fetch_deps.sh.
LUA_DIR = .deps/lua-lamp
MONO_DIR = .deps/monocypher-4.0.2/src
LUA_MODULES = lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject lopcodes \
              lparser lstate lstring ltable ltm lundump lvm lzio lauxlib lbaselib \
              lcorolib lmathlib lstrlib ltablib lutf8lib
LUA_SOURCES = $(addprefix $(LUA_DIR)/,$(addsuffix .c,$(LUA_MODULES)))
MONO_SOURCES = $(MONO_DIR)/monocypher.c $(MONO_DIR)/optional/monocypher-ed25519.c
CORE_SOURCES = $(sort $(wildcard firmware/core/*.c))
LAMP_INC = -Ifirmware/core -I$(LUA_DIR) -I$(MONO_DIR) -I$(MONO_DIR)/optional
# Fewer nested C calls than Lua's default 200 keeps the C stack bounded.
LAMP_DEFS = -DLUAI_MAXCCALLS=120
LAMP_PROGRAMS = firmware/programs/prelude.lua firmware/programs/sunrise.lua

# Embedded Lua sources: firmware/programs/X.lua -> <dir>/X_lua.h
define embed_rule
$(1)/%_lua.h: firmware/programs/%.lua scripts/embed.py
	@mkdir -p $(1)
	$(PYTHON) scripts/embed.py $$< $$@ $$*_lua
endef

HOST_BUILD = build/host
HOST_CC ?= cc
HOST_GEN = $(HOST_BUILD)/gen
HOST_WARN = -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
HOST_CFLAGS = -std=gnu11 -O2 -g $(LAMP_DEFS) $(LAMP_INC) -I$(HOST_GEN) -MMD -MP
HOST_CORE_OBJ = $(addprefix $(HOST_BUILD)/obj/,$(notdir $(CORE_SOURCES:.c=.o))) $(HOST_BUILD)/obj/sim.o
HOST_DEP_OBJ = $(addprefix $(HOST_BUILD)/obj/,$(notdir $(LUA_SOURCES:.c=.o) $(MONO_SOURCES:.c=.o)))
HOST_GEN_H = $(HOST_GEN)/prelude_lua.h $(HOST_GEN)/sunrise_lua.h

$(eval $(call embed_rule,$(HOST_GEN)))

.PHONY: host sim
host: $(HOST_BUILD)/lamp-sim

sim: host
	$(HOST_BUILD)/lamp-sim --show

$(HOST_BUILD)/lamp-sim: $(HOST_CORE_OBJ) $(HOST_DEP_OBJ)
	$(HOST_CC) $^ -lm -o $@

$(HOST_BUILD)/obj/%.o: firmware/core/%.c $(HOST_GEN_H) Makefile
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) $(HOST_WARN) -c $< -o $@

$(HOST_BUILD)/obj/sim.o: firmware/host/sim.c Makefile
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) $(HOST_WARN) -c $< -o $@

$(HOST_BUILD)/obj/%.o: $(LUA_DIR)/%.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

$(HOST_BUILD)/obj/%.o: $(MONO_DIR)/%.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

$(HOST_BUILD)/obj/%.o: $(MONO_DIR)/optional/%.c
	@mkdir -p $(dir $@)
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

-include $(HOST_CORE_OBJ:.o=.d)

# APP=lamp on the FR3091E-C: the core, Lua and Monocypher, compiled without
# the SDK's forced fr30xx.h so its macros can't collide with them. Objects
# get prefixes so the linker script can place them (firmware/ram_lamp.ld).
# LAMP_FLASH_WRITE=1 lets the firmware write its flash storage region.
LAMP_GEN = $(BUILD)/gen
LAMP_GEN_H = $(LAMP_GEN)/prelude_lua.h $(LAMP_GEN)/sunrise_lua.h
LAMP_CORE = $(filter-out firmware/core/packet.c,$(CORE_SOURCES))
LAMP_OBJECTS = $(addprefix $(BUILD)/core_,$(notdir $(LAMP_CORE:.c=.o))) \
               $(addprefix $(BUILD)/lua_,$(notdir $(LUA_SOURCES:.c=.o))) \
               $(addprefix $(BUILD)/mono_,$(notdir $(MONO_SOURCES:.c=.o)))
OBJECTS += $(LAMP_OBJECTS)
LAMP_CFLAGS = $(CPU_FLAGS) -std=gnu11 -O2 -g3 -fsigned-char -ffunction-sections -fdata-sections \
              -MMD -MP $(LAMP_DEFS) $(LAMP_INC) -I$(LAMP_GEN) -DLAMP_FLASH_WRITE=$(LAMP_FLASH_WRITE) \
              -DVM_ASYNC_BUDGET
CPPFLAGS += -I$(LAMP_GEN) -DLAMP_FLASH_WRITE=$(LAMP_FLASH_WRITE)
# RAM builds have room for 16 KiB programs (two copies: running and uploading).
ifneq ($(strip $(RAM)),)
LAMP_CFLAGS += -DSTORE_PROGRAM_MAX=16368
endif

$(eval $(call embed_rule,$(LAMP_GEN)))

$(BUILD)/core_%.o: firmware/core/%.c $(LAMP_GEN_H) Makefile
	@mkdir -p $(dir $@)
	$(CC) $(LAMP_CFLAGS) -Wall -Wno-unused-parameter -c $< -o $@

$(BUILD)/lua_%.o: $(LUA_DIR)/%.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(LAMP_CFLAGS) -Os -c $< -o $@

$(BUILD)/mono_%.o: $(MONO_DIR)/%.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(LAMP_CFLAGS) -Os -c $< -o $@

$(BUILD)/mono_%.o: $(MONO_DIR)/optional/%.c Makefile
	@mkdir -p $(dir $@)
	$(CC) $(LAMP_CFLAGS) -Os -c $< -o $@

$(BUILD)/lamp.o: $(LAMP_GEN_H)
# The $(ELF) rule above expanded $(OBJECTS) before these were added.
$(ELF): $(LAMP_OBJECTS)

-include $(LAMP_OBJECTS:.o=.d)
