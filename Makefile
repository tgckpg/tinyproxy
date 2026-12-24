.DEFAULT_GOAL := all

PROJECT_ROOT := $(CURDIR)

include mk/common.mk
include mk/libevent.mk
include mk/man.mk

BIN := $(BIN_DIR)/tinyproxy$(EXEEXT)

SRC := $(wildcard $(SRC_DIR)/*.c)

CFLAGS += -ffile-prefix-map=$(SRC_DIR)/=

all: $(BIN)

$(BIN): $(SRC) $(wildcard $(SRC_DIR)/*.h) $(LIBEVENT_DEPS)
	mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $(SRC) $(LDFLAGS) $(LDLIBS)

strip: $(BIN)
ifeq ($(UNAME_S),Darwin)
	$(error strip target is not supported on macOS; build without stripping, or strip inside the Linux/Alpine container)
else
	$(STRIP) $(BIN)
endif

test-udp-wildcard: $(BIN)
	TINYPROXY_BIN="$(BIN)" python3 -c 'import asyncio; from tests.run_tests import run_module_tests, test_udp_wildcard; asyncio.run(run_module_tests(test_udp_wildcard))'

test-rudp: $(BIN)
	TINYPROXY_BIN="$(BIN)" python3 -m unittest -v tests.test_rudp tests.test_rudp_reverse tests.test_rudp_push

test: $(BIN) test-rudp
	$(TEST_FLAGS) python3 -m tests.run_tests $(BIN)

clean: clean-man
	rm -rf $(BIN_DIR)

distclean: clean clean-libevent
	rm -rf $(BUILD_DIR)

install: install-man $(BIN)
	cp -a bin/tinyproxy /usr/local/bin/tinyproxy

uninstall: uninstall-man $(BIN)
	rm -f /usr/local/bin/tinyproxy

.PHONY: all clean distclean test test-udp-wildcard test-rudp strip install uninstall
