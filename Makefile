# Native Windows build (TDM-GCC / MinGW-w64 + SDL2)
CC      = gcc
SDL     = thirdparty/sdl2
CFLAGS  = -O2 -g -fno-strict-aliasing -DSDL_MAIN_HANDLED -I$(SDL)/include -Isrc -Igen
GENFLAGS= -O1 -fno-strict-aliasing -w -Isrc -Igen
LDFLAGS = -L$(SDL)/lib/x64 -lSDL2 -lm
BUILD   = build

GEN_SRC = $(wildcard gen/rec_*.c)
SRC     = $(wildcard src/*.c)
OBJ     = $(patsubst gen/%.c,$(BUILD)/gen/%.o,$(GEN_SRC)) $(patsubst src/%.c,$(BUILD)/src/%.o,$(SRC))

# stop make from trying to regenerate makefiles via built-in rules
.DEFAULT_GOAL := all
Makefile Makefile.web: ;

all: $(BUILD)/as_port.exe

$(BUILD)/as_port.exe: $(OBJ)
	$(CC) -o $@ $(OBJ) $(LDFLAGS)
	cp $(SDL)/lib/x64/SDL2.dll $(BUILD)/

$(BUILD)/gen/%.o: gen/%.c src/recomp.h gen/rec_funcs.h
	@mkdir -p $(BUILD)/gen
	$(CC) $(GENFLAGS) -c $< -o $@

$(BUILD)/src/%.o: src/%.c src/recomp.h src/host.h src/gl.h third_src/stb_truetype.h
	@mkdir -p $(BUILD)/src
	$(CC) $(CFLAGS) -Wall -Wno-unused-function -Wno-misleading-indentation -c $< -o $@

clean:
	rm -rf $(BUILD)
