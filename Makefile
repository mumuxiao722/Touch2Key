# touch2key main program build
# SPDX-License-Identifier: GPL-3.0-only
CC = clang
BUILD := build
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wno-unused-parameter -Iinclude -I$(BUILD) \
          $(shell pkg-config --cflags wayland-client libudev)
LDFLAGS += $(shell pkg-config --libs wayland-client libudev) -lpthread -lm -ldl

PROTO_XML := protocols/wlr-layer-shell-unstable-v1.xml
PROTO_H := $(BUILD)/wlr-layer-shell-unstable-v1-client-protocol.h
PROTO_C := $(BUILD)/wlr-layer-shell-unstable-v1-protocol.c
PROTO_OBJ := $(BUILD)/wlr-layer-shell-unstable-v1-protocol.o
XDG_XML := protocols/xdg-shell.xml
XDG_H := $(BUILD)/xdg-shell-client-protocol.h
XDG_C := $(BUILD)/xdg-shell-protocol.c
XDG_OBJ := $(BUILD)/xdg-shell-protocol.o
VP_XML := protocols/wlr-virtual-pointer-unstable-v1.xml
VP_H := $(BUILD)/wlr-virtual-pointer-unstable-v1-client-protocol.h
VP_C := $(BUILD)/wlr-virtual-pointer-unstable-v1-protocol.c
VP_OBJ := $(BUILD)/wlr-virtual-pointer-unstable-v1-protocol.o
XDGO_XML := protocols/xdg-output-unstable-v1.xml
XDGO_H := $(BUILD)/xdg-output-unstable-v1-client-protocol.h
XDGO_C := $(BUILD)/xdg-output-unstable-v1-protocol.c
XDGO_OBJ := $(BUILD)/xdg-output-unstable-v1-protocol.o
VPORT_XML := protocols/viewporter.xml
VPORT_H := $(BUILD)/viewporter-client-protocol.h
VPORT_C := $(BUILD)/viewporter-protocol.c
VPORT_OBJ := $(BUILD)/viewporter-protocol.o

LIB_SRCS := src/util.c src/json.c src/semantics.c src/config.c src/state.c \
            src/worker.c src/output.c src/input.c src/render.c src/probe.c \
            src/overlay.c src/session.c src/sway.c src/vtouch.c
LIB_OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(LIB_SRCS))
MAIN_OBJ := $(BUILD)/main.o
TARGET := $(BUILD)/touch2key
WORKER := $(BUILD)/touch2key-te-worker
WLSCALE := $(BUILD)/libtouch2key-wlscale.so

TEST_SRCS := tests/test_main.c
TEST_BIN := $(BUILD)/test_touch2key
INJECT_BIN := $(BUILD)/touch_inject

all: $(TARGET) $(WORKER) $(WLSCALE)

$(BUILD):
	mkdir -p $(BUILD)

$(PROTO_H): $(PROTO_XML) | $(BUILD)
	wayland-scanner client-header $< $@

$(PROTO_C): $(PROTO_XML) | $(BUILD)
	wayland-scanner private-code $< $@

$(PROTO_OBJ): $(PROTO_C) $(PROTO_H) | $(BUILD)
	$(CC) $(CFLAGS) -c $(PROTO_C) -o $@

$(XDG_H): $(XDG_XML) | $(BUILD)
	wayland-scanner client-header $< $@

$(XDG_C): $(XDG_XML) | $(BUILD)
	wayland-scanner private-code $< $@

$(XDG_OBJ): $(XDG_C) $(XDG_H) | $(BUILD)
	$(CC) $(CFLAGS) -c $(XDG_C) -o $@

$(VP_H): $(VP_XML) | $(BUILD)
	wayland-scanner client-header $< $@

$(VP_C): $(VP_XML) | $(BUILD)
	wayland-scanner private-code $< $@

$(VP_OBJ): $(VP_C) $(VP_H) | $(BUILD)
	$(CC) $(CFLAGS) -c $(VP_C) -o $@

$(XDGO_H): $(XDGO_XML) | $(BUILD)
	wayland-scanner client-header $< $@

$(XDGO_C): $(XDGO_XML) | $(BUILD)
	wayland-scanner private-code $< $@

$(XDGO_OBJ): $(XDGO_C) $(XDGO_H) | $(BUILD)
	$(CC) $(CFLAGS) -c $(XDGO_C) -o $@

$(VPORT_H): $(VPORT_XML) | $(BUILD)
	wayland-scanner client-header $< $@

$(VPORT_C): $(VPORT_XML) | $(BUILD)
	wayland-scanner private-code $< $@

$(VPORT_OBJ): $(VPORT_C) $(VPORT_H) | $(BUILD)
	$(CC) $(CFLAGS) -c $(VPORT_C) -o $@

HDRS := $(wildcard include/*.h)
$(BUILD)/%.o: src/%.c $(HDRS) $(PROTO_H) $(VP_H) $(XDGO_H) $(VPORT_H) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(LIB_OBJS) $(MAIN_OBJ) $(PROTO_OBJ) $(XDG_OBJ) $(VP_OBJ) $(XDGO_OBJ) $(VPORT_OBJ) | $(BUILD)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(WORKER): src/te_worker.c include/te_ipc.h | $(BUILD)
	$(CC) -O2 -g -std=c11 -Wall -Wextra -Iinclude $< -o $@ -lpthread

$(WLSCALE): src/wlscale_shim.c $(XDG_H) | $(BUILD)
	$(CC) -O2 -g -std=c11 -Wall -Wextra -fPIC -shared -Iinclude -I$(BUILD) \
		src/wlscale_shim.c -o $@ $(shell pkg-config --libs wayland-client) -ldl

$(TEST_BIN): $(TEST_SRCS) $(LIB_OBJS) $(PROTO_OBJ) $(XDG_OBJ) $(VP_OBJ) $(XDGO_OBJ) $(VPORT_OBJ) | $(BUILD)
	$(CC) $(CFLAGS) $(TEST_SRCS) $(LIB_OBJS) $(PROTO_OBJ) $(XDG_OBJ) $(VP_OBJ) $(XDGO_OBJ) $(VPORT_OBJ) -o $@ $(LDFLAGS)

$(INJECT_BIN): tests/touch_inject.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

test: $(TARGET) $(WORKER) $(TEST_BIN) $(INJECT_BIN)
	./$(TEST_BIN)

clean:
	rm -rf $(BUILD)

.PHONY: all clean test
