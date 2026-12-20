CC ?= gcc
ROOT := ../..
BUILD := build
CFLAGS := -std=gnu11 -Wall -Wextra -Werror -g -O0 -fsanitize=address,undefined \
          -D_DEFAULT_SOURCE -D_BSD_SOURCE \
          -Istubs -I$(ROOT)/src \
          -DVOIDSHELL_CONFIG_PATH='"$(CURDIR)/$(BUILD)/config.ini"' \
          -DVOIDSHELL_LOGS_DIR='"$(CURDIR)/$(BUILD)/logs"'

SRCS := \
    $(ROOT)/src/utils.c \
    $(ROOT)/src/http_util.c \
    $(ROOT)/src/logging.c \
    $(ROOT)/src/config.c \
    $(ROOT)/src/globals.c \
    $(ROOT)/src/instance.c \
    $(ROOT)/src/launch.c \
    stubs.c \
    test_voidshell.c

.PHONY: test clean

test: $(BUILD)/test_voidshell
	./$(BUILD)/test_voidshell

$(BUILD)/test_voidshell: $(SRCS) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(SRCS) -lpthread

$(BUILD):
	mkdir -p $(BUILD)/logs

clean:
	rm -rf $(BUILD)
