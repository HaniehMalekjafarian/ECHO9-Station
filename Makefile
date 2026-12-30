# AgentOS M1: incremental C build and reproducible instructor checks.
CC = gcc
PYTHON = python3
PKG_CONFIG = pkg-config

CFLAGS = -std=c11 -Wall -Wextra -Werror -pedantic -g -Iinclude
CFLAGS += $(shell $(PKG_CONFIG) --cflags json-c libcurl)
LDLIBS = $(shell $(PKG_CONFIG) --libs json-c libcurl)

TARGET = build/agentos
SOURCES = src/main.c src/protocol.c src/backend.c src/ollama_backend.c src/request_dispatcher.c src/process_manager.c src/agentos_runtime.c src/control_plane.c
OBJECTS = $(patsubst src/%.c,build/%.o,$(SOURCES))
DEPFILES = $(OBJECTS:.o=.d)

.PHONY: all run clean doctor test

all: $(TARGET)

# The Makefile prerequisite also rebuilds on compiler-flag changes.
$(TARGET): $(OBJECTS) Makefile
	$(CC) $(CFLAGS) -o $@ $(OBJECTS) $(LDLIBS)

build/%.o: src/%.c Makefile | build
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

build:
	mkdir -p $@

# Missing .d files are expected on the very first build.
-include $(DEPFILES)

run: all
	./$(TARGET)

# Check the tools used by Dockerfile and the two C libraries.
doctor:
	@command -v $(CC) >/dev/null || { echo "Missing C compiler: $(CC)" >&2; exit 1; }
	@command -v $(PYTHON) >/dev/null || { echo "Missing Python: $(PYTHON)" >&2; exit 1; }
	@command -v $(PKG_CONFIG) >/dev/null || { echo "Missing pkg-config" >&2; exit 1; }
	@$(PKG_CONFIG) --exists json-c libcurl || { echo "Missing json-c/libcurl development packages" >&2; exit 1; }
	@echo "PASS: C compiler, Python, json-c and libcurl available"

test: all
	$(PYTHON) tests/run_all.py

clean:
	rm -rf build

# Phase 2 builds independently of the Phase 1 server and its libraries.
M2_BUILD_DIR ?= build/m2
M2_CFLAGS = -std=c11 -Wall -Wextra -Werror -pedantic -g -Iinclude -pthread $(M2_SANITIZERS)
M2_LDFLAGS = -pthread -rdynamic $(M2_SANITIZERS)
M2_MODULES = agentos_lockdep agentos_pip agentos_tx agentos_mutex harness_sched echo9_crisis_sim
M2_LIB_OBJECTS = $(addprefix $(M2_BUILD_DIR)/,$(addsuffix .o,$(M2_MODULES)))
M2_OBJECTS = $(M2_LIB_OBJECTS) $(M2_BUILD_DIR)/test_atv_runner.o $(M2_BUILD_DIR)/echo9_sim_main.o
M2_LIB = $(M2_BUILD_DIR)/libagentos_sync.a

.PHONY: m2 test-m2 sim-m2 asan-m2 tsan-m2

m2: $(M2_BUILD_DIR)/test_atv $(M2_BUILD_DIR)/echo9_sim

test-m2: m2
	./$(M2_BUILD_DIR)/test_atv

sim-m2: $(M2_BUILD_DIR)/echo9_sim
	./$(M2_BUILD_DIR)/echo9_sim

asan-m2:
	$(MAKE) M2_BUILD_DIR=build/m2-asan M2_SANITIZERS=-fsanitize=address,leak test-m2

tsan-m2:
	$(MAKE) M2_BUILD_DIR=build/m2-tsan M2_SANITIZERS=-fsanitize=thread test-m2

$(M2_BUILD_DIR):
	mkdir -p $@

$(M2_BUILD_DIR)/%.o: src/%.c Makefile | $(M2_BUILD_DIR)
	$(CC) $(M2_CFLAGS) -MMD -MP -c $< -o $@

$(M2_BUILD_DIR)/test_atv_runner.o: tests/test_atv_runner.c Makefile | $(M2_BUILD_DIR)
	$(CC) $(M2_CFLAGS) -MMD -MP -c $< -o $@

$(M2_LIB): $(M2_LIB_OBJECTS)
	$(AR) rcs $@ $^

$(M2_BUILD_DIR)/test_atv: $(M2_BUILD_DIR)/test_atv_runner.o $(M2_LIB)
	$(CC) $(M2_LDFLAGS) $^ -o $@

$(M2_BUILD_DIR)/echo9_sim: $(M2_BUILD_DIR)/echo9_sim_main.o $(M2_LIB)
	$(CC) $(M2_LDFLAGS) $^ -o $@

-include $(M2_OBJECTS:.o=.d)

# ---------------------------------------------------------------------------
# Phase 3 — multicore scheduler on top of YOUR Phase 2 runtime
# ---------------------------------------------------------------------------
M3_BUILD_DIR ?= build/m3
M3_CFLAGS = -std=c11 -Wall -Wextra -Werror -pedantic -g -Iinclude -pthread $(M3_SANITIZERS)
M3_LDFLAGS = -pthread -rdynamic $(M3_SANITIZERS)
M3_CORE = $(M2_MODULES) harness_cpu
M3_CORE_OBJECTS = $(addprefix $(M3_BUILD_DIR)/,$(addsuffix .o,$(M3_CORE)))
# Your scheduler: every src/sched_*.c
M3_SCHED_OBJECTS = $(patsubst src/%.c,$(M3_BUILD_DIR)/%.o,$(wildcard src/sched_*.c))
M3_LIB = $(M3_BUILD_DIR)/libagentos_core.a

.PHONY: m3 test-m3 asan-m3 tsan-m3

m3: $(M3_BUILD_DIR)/test_atv $(M3_BUILD_DIR)/test_p3_contract $(M3_BUILD_DIR)/test_p3_smoke

test-m3: m3
	./$(M3_BUILD_DIR)/test_atv
	./$(M3_BUILD_DIR)/test_p3_contract
	./$(M3_BUILD_DIR)/test_p3_smoke

asan-m3:
	$(MAKE) M3_BUILD_DIR=build/m3-asan M3_SANITIZERS=-fsanitize=address,leak test-m3

tsan-m3:
	$(MAKE) M3_BUILD_DIR=build/m3-tsan M3_SANITIZERS=-fsanitize=thread test-m3

$(M3_BUILD_DIR):
	mkdir -p $@

$(M3_BUILD_DIR)/%.o: src/%.c Makefile | $(M3_BUILD_DIR)
	$(CC) $(M3_CFLAGS) -MMD -MP -c $< -o $@

$(M3_BUILD_DIR)/%.o: tests/%.c Makefile | $(M3_BUILD_DIR)
	$(CC) $(M3_CFLAGS) -MMD -MP -c $< -o $@

$(M3_LIB): $(M3_CORE_OBJECTS)
	ar rcs $@ $^

$(M3_BUILD_DIR)/test_atv: $(M3_BUILD_DIR)/test_atv_runner.o $(M3_LIB)
	$(CC) $^ $(M3_LDFLAGS) -o $@

# Contract tests bring their own in-test scheduler, never yours.
$(M3_BUILD_DIR)/test_p3_contract: $(M3_BUILD_DIR)/test_p3_contract.o $(M3_LIB)
	$(CC) $^ $(M3_LDFLAGS) -o $@

$(M3_BUILD_DIR)/test_p3_smoke: $(M3_BUILD_DIR)/test_p3_smoke.o $(M3_SCHED_OBJECTS) $(M3_LIB)
	$(CC) $^ $(M3_LDFLAGS) -o $@

-include $(wildcard $(M3_BUILD_DIR)/*.d)

# ---------------------------------------------------------------------------
# Phase 4 — Reactor Crisis resource manager & deadlock handling
# ---------------------------------------------------------------------------
M4_BUILD_DIR ?= build/m4
M4_CFLAGS = -std=c11 -Wall -Wextra -Werror -pedantic -g -Iinclude -pthread $(M4_SANITIZERS)
M4_LDFLAGS = -pthread -rdynamic $(M4_SANITIZERS)
M4_CORE = $(M2_MODULES) harness_res
M4_CORE_OBJECTS = $(addprefix $(M4_BUILD_DIR)/,$(addsuffix .o,$(M4_CORE)))
M4_M2_OBJECTS = $(addprefix $(M4_BUILD_DIR)/,$(addsuffix .o,$(M2_MODULES)))
# Your resource manager: every src/res_*.c
M4_RES_OBJECTS = $(patsubst src/%.c,$(M4_BUILD_DIR)/%.o,$(wildcard src/res_*.c))
M4_SCHED_OBJECTS = $(patsubst src/%.c,$(M4_BUILD_DIR)/%.o,$(wildcard src/sched_*.c))
M4_LIB = $(M4_BUILD_DIR)/libagentos_res_core.a

.PHONY: m4 test-m4 asan-m4 tsan-m4 crisis-m4

m4: $(M4_BUILD_DIR)/test_atv $(M4_BUILD_DIR)/test_p4_contract $(M4_BUILD_DIR)/test_p4_smoke

test-m4: m4
	./$(M4_BUILD_DIR)/test_atv
	./$(M4_BUILD_DIR)/test_p4_contract
	./$(M4_BUILD_DIR)/test_p4_smoke

asan-m4:
	$(MAKE) M4_BUILD_DIR=build/m4-asan M4_SANITIZERS=-fsanitize=address,leak test-m4

tsan-m4:
	$(MAKE) M4_BUILD_DIR=build/m4-tsan M4_SANITIZERS=-fsanitize=thread test-m4

crisis-m4: $(M4_BUILD_DIR)/crisis_p3p4
	./$(M4_BUILD_DIR)/crisis_p3p4

$(M4_BUILD_DIR):
	mkdir -p $@

$(M4_BUILD_DIR)/%.o: src/%.c Makefile | $(M4_BUILD_DIR)
	$(CC) $(M4_CFLAGS) -MMD -MP -c $< -o $@

$(M4_BUILD_DIR)/%.o: tests/%.c Makefile | $(M4_BUILD_DIR)
	$(CC) $(M4_CFLAGS) -MMD -MP -c $< -o $@

$(M4_LIB): $(M4_CORE_OBJECTS)
	ar rcs $@ $^

$(M4_BUILD_DIR)/test_atv: $(M4_BUILD_DIR)/test_atv_runner.o $(M4_LIB)
	$(CC) $^ $(M4_LDFLAGS) -o $@

# Contract tests bring their own in-test resource manager, never yours.
$(M4_BUILD_DIR)/test_p4_contract: $(M4_BUILD_DIR)/test_p4_contract.o $(M4_LIB)
	$(CC) $^ $(M4_LDFLAGS) -o $@

$(M4_BUILD_DIR)/test_p4_smoke: $(M4_BUILD_DIR)/test_p4_smoke.o $(M4_RES_OBJECTS) $(M4_LIB)
	$(CC) $^ $(M4_LDFLAGS) -o $@

# P3+P4 integration bridge: deliberately omits harness_cpu.o and harness_res.o.
$(M4_BUILD_DIR)/crisis_p3p4: $(M4_BUILD_DIR)/p4_p3_bridge.o $(M4_RES_OBJECTS) $(M4_SCHED_OBJECTS) $(M4_M2_OBJECTS)
	$(CC) $^ $(M4_LDFLAGS) -o $@

-include $(wildcard $(M4_BUILD_DIR)/*.d)
