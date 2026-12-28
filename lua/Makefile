# Lighting programs for the lamp (docs/lua-programs.md).
#
#   make -C lua                      bundle every program into build/lua/
#   make -C lua test                 syntax check and host-Lua tests
#   make -C lua push                 test, then upload PROGRAM to LAMP (admin key)
#   make -C lua where LINE=123       source file and line of a bundle line
#   make -C lua show                 diff the program running on the lamp with the bundle
#
# Each program is a directory with a main.lua; `require("name")` finds
# name.lua there or in lib/.

ROOT := ..
PYTHON ?= python3
LUA ?= $(shell command -v lua5.4 || command -v lua)
LUAC ?= $(shell command -v luac5.4 || command -v luac)
PROGRAM ?= home
LAMP ?= lamp.local
H12D0 = $(ROOT)/tools/h12d0 --host $(LAMP)
OUT = $(ROOT)/build/lua
BUNDLE = $(PYTHON) $(ROOT)/scripts/lua_bundle.py
PROGRAMS = $(patsubst %/main.lua,%,$(wildcard */main.lua))

.PHONY: all test push where show $(PROGRAMS)
all: $(PROGRAMS)

# Bundling takes milliseconds, so always rebuild rather than track modules.
$(PROGRAMS):
	@$(BUNDLE) $@/main.lua -L lib -o $(OUT)/$@.lua
	@$(LUAC) -p $(OUT)/$@.lua

test: all
	@echo "== cost model"; H12D0_ROOT=$(ROOT) $(LUA) test/test_model.lua
	@for p in $(PROGRAMS); do \
	    if [ -f test/test_$$p.lua ]; then \
	        echo "== $$p"; H12D0_ROOT=$(ROOT) $(LUA) test/test_$$p.lua $(OUT)/$$p.lua || exit 1; \
	    fi; \
	done

push: test
	$(H12D0) load $(OUT)/$(PROGRAM).lua --name $(PROGRAM)

where: $(PROGRAM)
	@$(BUNDLE) $(PROGRAM)/main.lua -L lib --where $(LINE)

show: $(PROGRAM)
	@$(H12D0) show | diff -u - $(OUT)/$(PROGRAM).lua && echo "the lamp runs the current $(PROGRAM)"
