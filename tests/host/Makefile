# Host unit tests for components/can_gateway/gateway_core.h.
#
# gateway_core.h is deliberately ESPHome-free and IDF-free so the exact code
# that runs in the RX interrupt also compiles and runs under a plain host
# toolchain (see the header's own comment). This target is that toolchain.
# Runtime regression cases extract only our own component code using Python's
# standard library. The host build does not need the ESPHome package.
#
# Isolation rule: component glue compiled against host stubs MUST live in
# test_glue_<name>.cpp. Each gets build/glue_<name>, sharing main.cpp/harness.h
# but never another glue test's objects or run_tests. Otherwise incompatible
# esphome:: types/inline functions violate the ODR and silently run wrong code.
# Freestanding core tests alone belong in run_tests. gluecheck rejects stub
# headers and extracted glue runtime includes in its compiler dependencies.
#
#   make -C tests/host            build and run everything
#   make -C tests/host FILTER=x   run only cases whose name contains x
#   make -C tests/host SAN=       build without sanitizers
#   make -C tests/host tsan       build and run everything with TSan in build-tsan (FILTER works)
#   make -C tests/host bench      run the hot-path microbenchmarks (bench.cpp)
#   make -C tests/host coverage   report-only clang coverage in build-cov (no sanitizers)
#   make -C tests/host fuzz-smoke replay seed corpora + seeded mutations, ASan+UBSan, build-fuzz-smoke
#   make -C tests/host fuzz       libFuzzer, clang only (CI blocking), build-fuzz; FUZZ_TIME=60 per target
#   make -C tests/host fuzz-seeds regenerate the synthetic seed corpora under fuzz/corpus/
#   script/coverage_py.sh         report-only Python coverage in coverage/python
#   make -C tests/host clean
#
# No CMake, no external test framework: the harness is harness.h, one header.
# Exit status is non-zero if any case fails, and the failing case is named on
# stdout with the file:line of every failed check.

CXX      ?= c++
CXXSTD   ?= -std=c++17
WARN     ?= -Wall -Wextra
OPT      ?= -O1 -g
# -fno-sanitize-recover matters: without it UBSan prints and continues, and CI
# would see exit 0 on a real finding.
SAN      ?= -fsanitize=address,undefined -fno-sanitize-recover=undefined
FILTER   ?=
COVERAGE_FLAGS ?=
ifeq ($(shell uname -s),Darwin)
LLVM_PROFDATA ?= xcrun llvm-profdata
LLVM_COV ?= xcrun llvm-cov
else
LLVM_PROFDATA ?= llvm-profdata
LLVM_COV ?= llvm-cov
endif
.DEFAULT_GOAL := all

CORE_DIR := ../../components/can_gateway
# sd_logger's tap translation (TapRecord -> LogRecord) is split into
# ESPHome-free headers for exactly this reason: it is where the two flag
# encodings collide, and a wrong bit produces a well-formed, quietly wrong log
# that a bench run cannot catch. SD_LOGGER_HOST_TEST switches its include of
# gateway_core.h from the ESPHome path to this -I path.
LOGGER_DIR := ../../components/sd_logger
# uds's core (catalog reader, decode, response validation, scheduler) is
# ESPHome-free by construction — the catalog fuzz cases in particular only mean
# something under ASan, which the device build cannot run. No define needed.
UDS_DIR  := ../../components/uds
# isotp's segmentation/reassembly core is likewise ESPHome-free. It had no host
# tier until 2026-07-30, when the bench found that no transfer needing a second
# flow-control block had ever actually run — see test_isotp_core.cpp's header.
ISOTP_DIR := ../../components/isotp
CCP_DIR := ../../components/ccp
# portal's core (resolver, envelope emitter, action parser) is ESPHome-free by construction.
PORTAL_DIR := ../../components/portal
BUILD    := build
BIN      := $(BUILD)/run_tests

# RulePatch lives in can_gateway.h, which cannot be included on the host (it
# pulls in ESPHome and ESP-IDF). Its class text is extracted verbatim so the
# tests exercise the real code rather than a copy that could drift.
GEN      := $(BUILD)/rule_patch_extracted.h
RUNTIME_GEN := $(BUILD)/gateway_runtime.stamp

GLUE_SRCS := $(sort $(wildcard test_glue_*.cpp))
GLUE_OBJS := $(GLUE_SRCS:%.cpp=$(BUILD)/%.o)
GLUE_BINS := $(GLUE_SRCS:test_glue_%.cpp=$(BUILD)/glue_%)
SRCS     := main.cpp $(filter-out $(GLUE_SRCS),$(sort $(wildcard test_*.cpp)))
LINBUS_DIR := ../../components/linbus
LINBUS_OBJS := $(BUILD)/lin_communication.o $(BUILD)/lin_protocol_handler.o
LINBUS_RUNTIME_OBJS := $(BUILD)/linbus.o $(BUILD)/lin_serial.o
CORE_OBJS := $(SRCS:%.cpp=$(BUILD)/%.o)
OBJS     := $(CORE_OBJS) $(GLUE_OBJS) $(LINBUS_OBJS) $(LINBUS_RUNTIME_OBJS)
DEPS     := $(OBJS:.o=.d)
BINS     := $(BIN) $(GLUE_BINS)

CXXFLAGS := $(CXXSTD) $(WARN) $(OPT) $(SAN) $(COVERAGE_FLAGS) -pthread -MMD -MP -I. -I$(BUILD) -I$(CORE_DIR) \
            -I$(LOGGER_DIR) -I$(UDS_DIR) -I$(ISOTP_DIR) -I$(CCP_DIR) -I$(PORTAL_DIR) -DSD_LOGGER_HOST_TEST
LDFLAGS  := $(SAN) $(COVERAGE_FLAGS) -pthread

# isotp's PSRAM buffers, with an allocator the test can make fail; the stubs stand in for two IDF headers.
$(BUILD)/test_glue_isotp_psram.o: CXXFLAGS += -DUSE_ISOTP_PSRAM -Iisotp_psram_stubs

# Exercise the filter-enabled decoder branch with protected entity filter storage.
$(BUILD)/test_glue_gateway_decode.o: CXXFLAGS += -DUSE_SENSOR_FILTER -DUSE_BINARY_SENSOR_FILTER -DUSE_TEXT_SENSOR_FILTER

# Execute the real UdsHub glue against a controlled ESPHome/transport boundary.
$(BUILD)/test_glue_uds_hub.o: CXXFLAGS += -Iuds_stubs -DUSE_SENSOR -DUSE_TEXT_SENSOR -DESPT_LATENCY -DESPCARS_UDS_LATENCY -DESPCARS_UDS_LATENCY_PUB

.PHONY: all test compile tsan coverage coverage-run bench lockcheck gluecheck clean \
        fuzz-smoke fuzz-smoke-run fuzz fuzz-run fuzz-seeds
all: test

# Keep TSan objects and generated runtime headers separate from ASan+UBSan.
# Append mandatory options last so caller options cannot turn findings into success.
# GCC's TSan does not model atomic_thread_fence, so a green run does not verify the seqlock fences in gateway_core.h and sd_diagnostics.h.
tsan:
	@$(MAKE) BUILD=build-tsan SAN=-fsanitize=thread \
	  TSAN_OPTIONS="$(TSAN_OPTIONS):halt_on_error=1:exitcode=66" test

# Reuse the complete binary graph, including each isolated glue executable.
# GNU make's built-in CXX=c++ is unsuitable on Linux (usually GCC); an explicit
# CXX from the environment/command line is honored and must be a matching clang.
coverage:
	@$(MAKE) BUILD=build-cov CXX="$(if $(filter default undefined,$(origin CXX)),clang++,$(CXX))" \
	  SAN= OPT="-O0 -g" COVERAGE_FLAGS="-fprofile-instr-generate -fcoverage-mapping" coverage-run

coverage-run: compile
	@python3 coverage_report.py --build "$(BUILD)" --llvm-profdata "$(LLVM_PROFDATA)" --llvm-cov "$(LLVM_COV)" $(BINS)

# Harness exit 2 means no match; tolerate it only with an explicit filter,
# and only when at least one binary matches. Preserve every other failure.
test: lockcheck gluecheck $(BINS)
	@matched=0; failed=0; \
	for bin in $(BINS); do \
	  if output=$$(./$$bin "$(FILTER)" 2>&1); then status=0; else status=$$?; fi; \
	  if [ $$status -eq 2 ] && [ -n "$(FILTER)" ]; then \
	    echo "== $$bin (no matching cases) =="; \
	  else \
	    echo "== $$bin =="; printf '%s\n' "$$output"; \
	    matched=1; \
	    if [ $$status -ne 0 ]; then failed=1; fi; \
	  fi; \
	done; \
	if [ $$matched -eq 0 ]; then echo "ERROR: no case matched the filter in any binary" >&2; exit 2; fi; \
	exit $$failed

## Build without running (useful when only the compile must be checked).
compile: lockcheck gluecheck $(BINS)

# Inspect transitive includes, not just direct #includes: a component header can
# pull in a stub via -Iuds_stubs/-Ilinbus_stubs. Also catch our generated glue
# headers, whose fakes can be inline rather than under a *_stubs directory.
# Match generated headers by basename so any build dir (build, build-tsan) is covered.
gluecheck: $(CORE_OBJS)
	@awk '\
	  $$0 ~ "(^|[ /])([^ /]+_)?stubs([/.]|$$)|(^|[ /])(transport(_ccp|_isotp)?_runtime[.]h|portal_runtime[.]h|gateway_[^ /]*[.]inc|sd_logger_[^ /]*[.]inc)" { \
	    printf "%s:%d: %s\n", FILENAME, FNR, $$0; bad = 1; \
	  } \
	  END { exit bad ? 1 : 0 }' $(CORE_OBJS:.o=.d) || { \
	  echo "ERROR: stub/glue include in run_tests; name the test test_glue_<name>.cpp" >&2; \
	  echo "       so it runs in its own executable. Do not link stubbed types together." >&2; exit 1; }

# The one sd_logger contract that no host case can reach: `index_mux_` is an
# `xSemaphoreCreateMutex()`, which is NOT recursive, and `IndexLock` waits
# portMAX_DELAY. So an `IndexLock` scope that grows to enclose ensure_room_(),
# commit_line_() or flush_block_() deadlocks the writer task permanently — no
# log line, no counter, no watchdog, just a component that stopped. The two are
# five lines apart today (sd_logger.cpp: the `#gap` marker takes the lock to
# read the discard window, gives it back, and only then reserves line room), so
# widening that scope is a plausible edit and not a hypothetical one.
#
# Same precedent as the RulePatch extraction below: a grep-shaped assertion over
# the component source, run before the binary is built, that fails loudly with
# the reason rather than being discovered on the bench. The scope is tracked by
# brace depth from the line the lock is declared on, with `//` comments stripped
# first; a lock declared and closed on a single line is not analysed (there are
# none, and the check errs toward silence rather than toward a false alarm).
lockcheck: $(LOGGER_DIR)/sd_logger.cpp
	@awk '\
	  { line = $$0; sub(/\/\/.*/, "", line) } \
	  line ~ /IndexLock[ \t]+[A-Za-z_]+[ \t]*\(/ { depth = 0; inlock = 1; start = FNR; next } \
	  inlock { \
	    opens = gsub(/\{/, "{", line); shuts = gsub(/\}/, "}", line); \
	    depth += opens - shuts; \
	    if (line ~ /(ensure_room_|commit_line_|flush_block_)[ \t]*\(/) { \
	      printf "%s:%d:%s   <-- inside the IndexLock taken at line %d\n", FILENAME, FNR, line, start; \
	      bad = 1; \
	    } \
	    if (depth < 0) inlock = 0; \
	  } \
	  END { exit bad ? 1 : 0 }' $< || { \
	  echo "ERROR: an IndexLock scope encloses a writer-buffer call (listed above)." >&2; \
	  echo "       index_mux_ is xSemaphoreCreateMutex() — not recursive — and IndexLock waits" >&2; \
	  echo "       portMAX_DELAY, so this deadlocks the writer task with nothing to notice it." >&2; \
	  echo "       Take the index lock, copy what you need out of it, give it back, and only then" >&2; \
	  echo "       reserve line room. Do not delete this check." >&2; exit 1; }

$(BIN): $(CORE_OBJS) Makefile
	@echo "  LD    $@"
	@$(CXX) $(CORE_OBJS) $(LDFLAGS) -o $@

$(GLUE_BINS): $(BUILD)/glue_%: $(BUILD)/main.o $(BUILD)/test_glue_%.o Makefile
	@echo "  LD    $@"
	@$(CXX) $(filter %.o,$^) $(LDFLAGS) -o $@

$(BUILD)/glue_linbus_self_test: $(LINBUS_OBJS)
$(BUILD)/glue_linbus_runtime: $(LINBUS_OBJS) $(LINBUS_RUNTIME_OBJS)

# Compile the production LIN tables/sender against host RTOS/UART adapters.
$(BUILD)/test_glue_linbus_runtime.o $(BUILD)/test_glue_linbus_self_test.o $(LINBUS_OBJS) $(LINBUS_RUNTIME_OBJS): CXXFLAGS += -Ilinbus_stubs -I$(LINBUS_DIR)

$(LINBUS_OBJS) $(LINBUS_RUNTIME_OBJS): $(BUILD)/%.o: $(LINBUS_DIR)/%.cpp | $(BUILD)
	@echo "  CXX   $<"
	@$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/%.o: %.cpp | $(GEN) $(RUNTIME_GEN)
	@echo "  CXX   $<"
	@$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/test_glue_portal.o $(BUILD)/test_glue_portal_no_ap.o $(BUILD)/test_glue_portal_no_auth.o: $(BUILD)/portal_runtime.h

$(BUILD)/portal_runtime.h: generate_portal_runtime.py coverage_mapping.py $(PORTAL_DIR)/portal.h $(PORTAL_DIR)/portal.cpp | $(BUILD)
	@python3 generate_portal_runtime.py "$(BUILD)"

$(BUILD)/test_glue_transport_runtime.o $(BUILD)/test_glue_isotp_spec.o $(BUILD)/test_glue_ccp_spec.o $(BUILD)/test_glue_ccp_no_write.o $(BUILD)/test_glue_isotp_psram.o: $(BUILD)/transport_runtime.h $(BUILD)/transport_ccp_runtime.h $(BUILD)/transport_isotp_runtime.h
$(BUILD)/test_glue_isotp_latency_rx.o $(BUILD)/test_glue_isotp_latency_tx.o: $(BUILD)/transport_runtime.h $(BUILD)/transport_ccp_runtime.h $(BUILD)/transport_isotp_runtime.h

$(BUILD)/test_glue_ccp_spec.o $(BUILD)/test_glue_isotp_spec.o: $(BUILD)/transport_observe_drain.inc

$(BUILD)/transport_observe_drain.inc $(BUILD)/transport_ccp_runtime.h $(BUILD)/transport_isotp_runtime.h: $(BUILD)/transport_runtime.h
	@test -f $@ || python3 generate_transport_runtime.py "$(BUILD)"

$(BUILD)/transport_runtime.h: generate_transport_runtime.py coverage_mapping.py $(CCP_DIR)/ccp.h $(CCP_DIR)/ccp.cpp $(CORE_DIR)/can_gateway.cpp $(ISOTP_DIR)/isotp.h $(ISOTP_DIR)/isotp.cpp | $(BUILD)
	@python3 generate_transport_runtime.py "$(BUILD)"

$(GEN): extract_rule_patch.py coverage_mapping.py $(CORE_DIR)/can_gateway.h $(CORE_DIR)/can_gateway.cpp | $(BUILD)
	@echo "  GEN   $@"
	@python3 extract_rule_patch.py "$@"

$(BUILD)/test_glue_gateway_diagnostics.o $(BUILD)/test_glue_gateway_statistics.o $(BUILD)/test_glue_gateway_hal_v1.o $(BUILD)/test_glue_gateway_hal_v2.o $(BUILD)/test_glue_gateway_priority_v1.o $(BUILD)/test_glue_gateway_priority_v2.o $(BUILD)/test_glue_gateway_esp32_recovery.o $(BUILD)/test_glue_gateway_decode.o $(BUILD)/test_glue_gateway_port.o $(BUILD)/test_glue_gateway_port_v2.o $(BUILD)/test_glue_gateway_rx.o $(BUILD)/test_glue_gateway_switch.o $(BUILD)/test_glue_gateway_frame_data.o $(BUILD)/test_glue_gateway_forward.o $(BUILD)/test_glue_gateway_senders.o: $(RUNTIME_GEN)

$(RUNTIME_GEN): extract_gateway_runtime.py coverage_mapping.py $(CORE_DIR)/can_gateway.h $(CORE_DIR)/can_gateway.cpp | $(BUILD)
	@echo "  GEN   gateway runtime (repository code only)"
	@python3 extract_gateway_runtime.py "$(BUILD)"
	@touch $@

# Microbenchmarks. A separate binary with separate flags, on purpose:
#   -O2, because -O1 does not inline the CAN_GATEWAY_CORE_INLINE hot path the
#        device build actually gets, so an -O1 number ranks the wrong things;
#   no sanitizers, because ASan/UBSan instrument exactly the atomics and bounds
#        checks these loops consist of — the result would time the instrumentation.
# The correctness gate stays `make`, which keeps -O1 and both sanitizers.
# bench.cpp does not use RulePatch, so it needs no $(GEN).
BENCH_BIN   := $(BUILD)/run_bench
BENCH_OPT   ?= -O2 -DNDEBUG
BENCH_FLAGS := $(CXXSTD) $(WARN) $(BENCH_OPT) -I. -I$(CORE_DIR) -I$(LOGGER_DIR) -DSD_LOGGER_HOST_TEST

bench: $(BENCH_BIN)
	@./$(BENCH_BIN) $(FILTER)

$(BENCH_BIN): bench.cpp $(CORE_DIR)/gateway_core.h $(LOGGER_DIR)/log_format.h $(LOGGER_DIR)/log_record.h | $(BUILD)
	@echo "  CXX   bench.cpp ($(BENCH_OPT), no sanitizers)"
	@$(CXX) $(BENCH_FLAGS) bench.cpp -o $@

# Fuzz targets (Q3, #129). One fuzz_<name>.cpp per parser of untrusted input; each defines
# only LLVMFuzzerTestOneInput and is linked two ways from the same sources:
#   fuzz-smoke  with fuzz_driver.cpp under the default compiler and ASan+UBSan: replays
#               fuzz/corpus/<name>/, then FUZZ_ITERATIONS seeded mutations (FUZZ_SEED). Fully
#               deterministic and blocking in CI. Fails on any sanitizer report, any FUZZ_CHECK,
#               and any FUZZ_COUNTER the target never reached.
#   fuzz        with libFuzzer (-fsanitize=fuzzer; Apple clang has none, so CI/Linux only), each
#               target FUZZ_TIME seconds from its corpus. New inputs go to $(BUILD)/corpus/<name>,
#               crashes to $(BUILD)/artifacts/<name>/. Blocking in CI since #211 (zero findings first).
# Known production findings keep their reproducer in fuzz/crashes/<name>/; that directory is
# never replayed by either target, so the blocking run stays green until the fix lands.
# Adding a target: fuzz_<name>.cpp + fuzz/corpus/<name>/ (the wildcard picks both up), plus any
# per-object flags/link objects below, mirroring the matching test_glue_* lines.
FUZZ_SRCS := $(filter-out fuzz_driver.cpp,$(sort $(wildcard fuzz_*.cpp)))
FUZZ_BINS := $(FUZZ_SRCS:%.cpp=$(BUILD)/%)
FUZZ_OBJS := $(FUZZ_SRCS:%.cpp=$(BUILD)/%.o) $(BUILD)/fuzz_driver.o
FUZZ_MAIN ?= $(BUILD)/fuzz_driver.o
FUZZ_ITERATIONS ?= 100000
FUZZ_SEED ?= 1
FUZZ_TIME ?= 60
FUZZ_SEED_GEN := $(BUILD)/fuzz_gen_seeds
FUZZ_SAN := -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined

fuzz-smoke:
	@$(MAKE) BUILD=build-fuzz-smoke fuzz-smoke-run

# FUZZ_ITERATIONS must be a positive integer here: 0 would replay the seeds only and switch off
# the "counter never reached" check, so a typo would pass having fuzzed nothing. The committed
# corpus must equal the generator's output (no hand-edited or stale seed, nothing private).
fuzz-smoke-run: $(FUZZ_BINS) $(FUZZ_SEED_GEN)
	@case "$(FUZZ_ITERATIONS)" in ''|*[!0-9]*|0|0*) \
	  echo "fuzz-smoke: FUZZ_ITERATIONS must be a positive integer, got '$(FUZZ_ITERATIONS)'" >&2; exit 2;; esac
	@rm -rf $(BUILD)/corpus-check && ./$(FUZZ_SEED_GEN) $(BUILD)/corpus-check >/dev/null && \
	  diff -r fuzz/corpus $(BUILD)/corpus-check >/dev/null || { \
	  echo "fuzz-smoke: fuzz/corpus differs from 'make fuzz-seeds' output (stale, extra or edited seed):" >&2; \
	  diff -rq fuzz/corpus $(BUILD)/corpus-check >&2; exit 1; }
	@failed=0; \
	for bin in $(FUZZ_BINS); do \
	  name=$${bin##*/fuzz_}; mkdir -p $(BUILD)/artifacts/$$name; \
	  ./$$bin --iterations $(FUZZ_ITERATIONS) --seed $(FUZZ_SEED) --artifact-dir $(BUILD)/artifacts/$$name \
	    fuzz/corpus/$$name || { echo "FAILED: $$bin" >&2; failed=1; }; \
	done; \
	exit $$failed

# Same CXX rule as coverage: GNU make's default c++ is usually GCC on Linux, which has no libFuzzer.
fuzz:
	@$(MAKE) BUILD=build-fuzz CXX="$(if $(filter default undefined,$(origin CXX)),clang++,$(CXX))" \
	  SAN="$(FUZZ_SAN)" FUZZ_MAIN= fuzz-run

fuzz-run: $(FUZZ_BINS)
	@failed=0; \
	for bin in $(FUZZ_BINS); do \
	  name=$${bin##*/fuzz_}; mkdir -p $(BUILD)/corpus/$$name $(BUILD)/artifacts/$$name; \
	  echo "== $$bin ($(FUZZ_TIME) s) =="; \
	  ./$$bin -max_total_time=$(FUZZ_TIME) -timeout=25 -print_final_stats=1 -artifact_prefix=$(BUILD)/artifacts/$$name/ \
	    $(BUILD)/corpus/$$name fuzz/corpus/$$name || { echo "FAILED: $$bin" >&2; failed=1; }; \
	done; \
	exit $$failed

$(FUZZ_BINS): $(BUILD)/fuzz_%: $(BUILD)/fuzz_%.o $(FUZZ_MAIN) Makefile
	@echo "  LD    $@"
	@$(CXX) $(filter %.o,$^) $(LDFLAGS) -o $@

$(FUZZ_OBJS): | $(BUILD)

# Q3-1: the LIN decoder through the same fixture and stubs as glue_linbus_runtime.
$(BUILD)/fuzz_lin.o: CXXFLAGS += -Ilinbus_stubs -I$(LINBUS_DIR)
$(BUILD)/fuzz_lin: $(LINBUS_OBJS) $(LINBUS_RUNTIME_OBJS)

# Q3-5: CcpHub through the ccp_s3 fixture's generated runtime extract (as test_glue_ccp_spec).
$(BUILD)/fuzz_ccp.o: $(BUILD)/transport_runtime.h $(BUILD)/transport_ccp_runtime.h $(BUILD)/transport_isotp_runtime.h

# Q3-7: collection_server.cpp's HTTP parsers, extracted with the sd_logger runtime (as glue_sd_logger).
$(BUILD)/fuzz_collection.o: $(BUILD)/sd_logger_runtime.stamp

# Q3-8: card reading — the tail scanners and clock-line parsers (pure headers) and
# sd_logger.cpp's raw FAT32 BPB parser, extracted into sd_logger_fat_bpb.inc.
$(BUILD)/fuzz_sdlog.o: $(BUILD)/sd_logger_runtime.stamp

# Seed corpora are generated from the repo's own encoders and fixtures, then checked in; this
# rewrites them byte-identically unless the generator changed. No sanitizers: it is a tool.
fuzz-seeds: $(FUZZ_SEED_GEN)
	@./$(FUZZ_SEED_GEN) fuzz/corpus

$(FUZZ_SEED_GEN): fuzz/gen_seeds.cpp uds_blob_builder.h Makefile | $(BUILD)
	@echo "  CXX   fuzz/gen_seeds.cpp"
	@$(CXX) $(CXXSTD) $(WARN) -O1 -I. -I$(UDS_DIR) -I$(ISOTP_DIR) fuzz/gen_seeds.cpp -o $@

-include $(FUZZ_OBJS:.o=.d)

$(BUILD):
	@mkdir -p $(BUILD)

$(OBJS): | $(BUILD)

clean:
	@rm -rf $(BUILD) build-tsan build-cov build-fuzz-smoke build-fuzz

-include $(DEPS)

$(BUILD)/sd_logger_runtime.stamp: extract_sd_logger_runtime.py coverage_mapping.py $(LOGGER_DIR)/sd_logger.cpp $(LOGGER_DIR)/sd_logger.h $(LOGGER_DIR)/collection_server.cpp $(LOGGER_DIR)/collection_server.h $(CORE_DIR)/can_gateway.h | $(BUILD)
	python3 extract_sd_logger_runtime.py "$(BUILD)"
	@touch $@

$(BUILD)/test_glue_sd_logger.o: $(BUILD)/sd_logger_runtime.stamp
