# touch2key main program build
# SPDX-License-Identifier: GPL-3.0-only
CC = clang
BUILD := build
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra -Wno-unused-parameter -Iinclude -I$(BUILD) \
          $(shell pkg-config --cflags wayland-client libudev)
LDFLAGS += $(shell pkg-config --libs wayland-client libudev) -lpthread -lm

PROTO_XML := protocols/wlr-layer-shell-unstable-v1.xml
PROTO_H := $(BUILD)/wlr-layer-shell-unstable-v1-client-protocol.h
PROTO_C := $(BUILD)/wlr-layer-shell-unstable-v1-protocol.c
PROTO_OBJ := $(BUILD)/wlr-layer-shell-unstable-v1-protocol.o
XDG_XML := protocols/xdg-shell.xml
XDG_H := $(BUILD)/xdg-shell-client-protocol.h
XDG_C := $(BUILD)/xdg-shell-protocol.c
XDG_OBJ := $(BUILD)/xdg-shell-protocol.o

LIB_SRCS := src/util.c src/json.c src/semantics.c src/config.c src/state.c \
            src/worker.c src/output.c src/input.c src/render.c src/probe.c \
            src/overlay.c src/session.c
LIB_OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(LIB_SRCS))
MAIN_OBJ := $(BUILD)/main.o
TARGET := $(BUILD)/touch2key
WORKER := $(BUILD)/touch2key-te-worker

TEST_SRCS := tests/test_main.c
TEST_BIN := $(BUILD)/test_touch2key
INJECT_BIN := $(BUILD)/touch_inject

all: $(TARGET) $(WORKER)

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

HDRS := $(wildcard include/*.h)
$(BUILD)/%.o: src/%.c $(HDRS) $(PROTO_H) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(LIB_OBJS) $(MAIN_OBJ) $(PROTO_OBJ) $(XDG_OBJ) | $(BUILD)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(WORKER): src/te_worker.c include/te_ipc.h | $(BUILD)
	$(CC) -O2 -g -std=c11 -Wall -Wextra -Iinclude $< -o $@ -lpthread

$(TEST_BIN): $(TEST_SRCS) $(LIB_OBJS) $(PROTO_OBJ) $(XDG_OBJ) | $(BUILD)
	$(CC) $(CFLAGS) $(TEST_SRCS) $(LIB_OBJS) $(PROTO_OBJ) $(XDG_OBJ) -o $@ $(LDFLAGS)

$(INJECT_BIN): tests/touch_inject.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@

test: $(TARGET) $(WORKER) $(TEST_BIN) $(INJECT_BIN)
	./$(TEST_BIN)

clean:
	rm -rf $(BUILD)

.PHONY: all clean test
