# Override anything on the command line, e.g.
#   make lat RATE=200000 COUNT=2000000 PARSE_CPU=6
#   make lat OPT="-O3 -march=native"
#   make sweep RATES="50000 100000 300000 600000"
#
# Results land in results/<timestamp>_<name>/ and one line per run in
# results/summary.csv.
# =============================================================================

# ---- toolchain ---------------------------------------------------------------
CXX      ?= g++
OPT      ?= -O2
CXXFLAGS ?= $(OPT) -std=c++20 -Wall -Wextra
LDFLAGS  ?=
PY       ?= python3

# ---- experiment parameters --------------------------------------------------
DATA       ?= itch/test1.itch
COUNT      ?= 5000000
RATE       ?= 100000
RATES      ?= 50000 100000 200000 400000
PORT       ?= 9999
RCVBUF     ?= 33554432
SAMPLE     ?= 1
RX_MODE    ?= recv
RX_BATCH   ?= 16
TRACE      ?= 1
SENDER_TSC ?= 1
SEND_BATCH ?= 1
REPLAY_CPU ?= 2
RX_CPU     ?= 3
PARSE_CPU  ?= 4
LOG_CPU    ?= 5
TAG        ?=

# ---- layout -----------------------------------------------------------------
B        := build
INC      := -Ispsc -Iorderbook -Ireciever
RUN      := scripts/run_pipeline.sh

SPSC_TEST_SRC := $(wildcard spsc/spsc_test.cpp)

BINS := $(B)/itch_replay $(B)/itch_count $(B)/itch_book \
        $(B)/itch_recv $(B)/itch_rev2 $(B)/itch_rev3

ifneq ($(SPSC_TEST_SRC),)
BINS += $(B)/spsc_test $(B)/spsc_test_tsan
endif

# Every experiment passes its settings to the runner through the environment.
export DATA COUNT PORT RCVBUF SAMPLE RX_MODE RX_BATCH TRACE SENDER_TSC SEND_BATCH \
	REPLAY_CPU RX_CPU PARSE_CPU LOG_CPU PY TAG
export BUILD_FLAGS := $(CXXFLAGS)

.PHONY: all help clean distclean unit book lat max sweep loss test

all: $(BINS)

# ---- build rules -------------------------------------------------------------

$(B):
	@mkdir -p $@

$(B)/itch_replay: itch/itch_replay.cpp itch/send_batch.hpp | $(B)
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDFLAGS)

$(B)/itch_count: itch/itch_count.cpp | $(B)
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDFLAGS)

$(B)/itch_book: orderbook/itch_book.cpp orderbook/orderbook.hpp | $(B)
	$(CXX) $(CXXFLAGS) $(INC) -o $@ $< $(LDFLAGS)

$(B)/itch_recv: reciever/itch_rev.cpp | $(B)
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDFLAGS)

$(B)/itch_rev2: reciever/itch_rev2.cpp spsc/spsc.hpp orderbook/orderbook.hpp | $(B)
	$(CXX) $(CXXFLAGS) -pthread $(INC) -o $@ $< $(LDFLAGS)

$(B)/itch_rev3: reciever/itch_rev3.cpp reciever/tsc.hpp spsc/spsc.hpp orderbook/orderbook.hpp | $(B)
	$(CXX) $(CXXFLAGS) -pthread $(INC) -o $@ $< $(LDFLAGS)

$(B)/spsc_test: spsc/spsc_test.cpp spsc/spsc.hpp | $(B)
	$(CXX) $(CXXFLAGS) -pthread $(INC) -o $@ $<

$(B)/spsc_test_tsan: spsc/spsc_test.cpp spsc/spsc.hpp | $(B)
	$(CXX) -O1 -g -std=c++20 -pthread -fsanitize=thread $(INC) -o $@ $<

# ---- experiments ------------------------------------------------------------

unit: $(BINS)
ifeq ($(SPSC_TEST_SRC),)
	@echo "unit: spsc/spsc_test.cpp not found - skipping"
else
	./$(B)/spsc_test 100000000
	./$(B)/spsc_test_tsan 2000000
endif

book: $(B)/itch_book
	@mkdir -p results
	./$(B)/itch_book $(DATA) AAPL --count $(COUNT) | tee results/book_check.txt
	@grep -q "missing_ref  = 0" results/book_check.txt && \
	 grep -q "over_exec    = 0" results/book_check.txt && \
	 grep -q "dup_ref      = 0" results/book_check.txt && \
	 echo "BOOK CHECK: PASS" || { echo "BOOK CHECK: FAIL"; exit 1; }

lat: $(B)/itch_rev3 $(B)/itch_replay
	MODE=rev3 RATE=$(RATE) NAME=lat$(RATE) $(RUN)

max: $(B)/itch_rev3 $(B)/itch_replay
	MODE=rev3 RATE=0 NAME=max $(RUN)

sweep: $(B)/itch_rev3 $(B)/itch_replay
	@for r in $(RATES); do \
	   MODE=rev3 RATE=$$r NAME=sweep$$r $(RUN) || exit 1; \
	done
	@echo
	column -s, -t < results/summary.csv

# Loss experiment: single-thread receiver, default kernel buffer vs RCVBUF.
loss: $(B)/itch_recv $(B)/itch_replay
	MODE=recv RATE=$(RATE) RCVBUF=0          NAME=loss_default $(RUN)
	MODE=recv RATE=$(RATE) RCVBUF=$(RCVBUF) NAME=loss_big     $(RUN)

# ---- offline order-book benchmark -------------------------------------------

START      ?= 1000000
REPEAT     ?= 5
BENCH_CPU  ?= 4

.PHONY: bench-book

$(B)/bench_book: benchmark/bench_book.cpp orderbook/orderbook.hpp | $(B)
	$(CXX) $(CXXFLAGS) $(INC) -o $@ $< $(LDFLAGS)

bench-book: $(B)/bench_book
	./$(B)/bench_book "$(DATA)" \
	    --start $(START) \
	    --count $(COUNT) \
	    --repeat $(REPEAT) \
	    --cpu $(BENCH_CPU)

# ---- PGO experiment: offline order-book benchmark ----------------------------

PGO_BASE_FLAGS ?= -O2
PGO_DIR        := $(abspath build/pgo-profile)
PGO_WORK       := build/pgo-work
PGO_EXE        := $(PGO_WORK)/bench_book

TRAIN_DATA     ?= itch/test1.itch
TRAIN_START    ?= 0
TRAIN_COUNT    ?= 5000000

EVAL_DATA      ?= itch/test1.itch
EVAL_START     ?= 5000000
EVAL_COUNT     ?= 5000000

PGO_CPU        ?= 4
PGO_REPEAT     ?= 5
PGO_RESULTS    ?= results/offline/pgo

PGO_COMMON := $(PGO_BASE_FLAGS) -std=c++20 -Wall -Wextra $(INC)

.PHONY: pgo-baseline pgo-train pgo-use pgo-build pgo-eval

# Normal executable, with no profiling instrumentation.
pgo-baseline:
	@mkdir -p "$(PGO_WORK)"
	$(CXX) $(PGO_COMMON) benchmark/bench_book.cpp \
	    -o "$(PGO_EXE)" $(LDFLAGS)
	cp "$(PGO_EXE)" build/bench_book_baseline

# Always start with a fresh profile.
pgo-train:
	@mkdir -p "$(PGO_WORK)" "$(PGO_RESULTS)"
	rm -rf "$(PGO_DIR)"
	@mkdir -p "$(PGO_DIR)"
	$(CXX) $(PGO_COMMON) -fprofile-generate="$(PGO_DIR)" \
	    benchmark/bench_book.cpp -o "$(PGO_EXE)" $(LDFLAGS)
	"$(PGO_EXE)" "$(TRAIN_DATA)" \
	    --start $(TRAIN_START) \
	    --count $(TRAIN_COUNT) \
	    --repeat 1 \
	    --cpu $(PGO_CPU) \
	    > "$(PGO_RESULTS)/training.csv"
	@test -n "$$(find "$(PGO_DIR)" -name '*.gcda' -type f -print -quit)" \
	    || { echo "ERROR: no profile files generated"; exit 1; }

# Rebuild at EXACTLY the same output path as the instrumented build.
pgo-use:
	@test -n "$$(find "$(PGO_DIR)" -name '*.gcda' -type f -print -quit)" \
	    || { echo "ERROR: run make pgo-train first"; exit 1; }
	$(CXX) $(PGO_COMMON) \
	    -fprofile-use="$(PGO_DIR)" \
	    -Werror=missing-profile -Werror=coverage-mismatch \
	    benchmark/bench_book.cpp -o "$(PGO_EXE)" $(LDFLAGS)
	cp "$(PGO_EXE)" build/bench_book_pgo

# Recursive calls deliberately enforce sequential execution, even with make -j.
pgo-build:
	$(MAKE) pgo-baseline
	$(MAKE) pgo-train
	$(MAKE) pgo-use

# Evaluate both preserved executables on identical data.
pgo-eval:
	@test -x build/bench_book_baseline \
	    || { echo "ERROR: baseline executable missing"; exit 1; }
	@test -x build/bench_book_pgo \
	    || { echo "ERROR: PGO executable missing"; exit 1; }
	@mkdir -p "$(PGO_RESULTS)"
	./build/bench_book_baseline "$(EVAL_DATA)" \
	    --start $(EVAL_START) \
	    --count $(EVAL_COUNT) \
	    --repeat $(PGO_REPEAT) \
	    --cpu $(PGO_CPU) \
	    > "$(PGO_RESULTS)/baseline.csv"
	./build/bench_book_pgo "$(EVAL_DATA)" \
	    --start $(EVAL_START) \
	    --count $(EVAL_COUNT) \
	    --repeat $(PGO_REPEAT) \
	    --cpu $(PGO_CPU) \
	    > "$(PGO_RESULTS)/pgo.csv"
	@echo "Results saved in $(PGO_RESULTS)"


test: unit book lat

# ---- housekeeping -----------------------------------------------------------

clean:
	rm -rf $(B)

distclean: clean
	rm -rf results

help:
	@sed -n '2,20p' Makefile | sed 's/^# \{0,1\}//'
	@echo "Variables (current values):"
	@echo "  DATA=$(DATA) COUNT=$(COUNT) RATE=$(RATE) RATES='$(RATES)'"
	@echo "  PORT=$(PORT) RCVBUF=$(RCVBUF) SAMPLE=$(SAMPLE) TAG=$(TAG)"
	@echo "  CPUs: REPLAY=$(REPLAY_CPU) RX=$(RX_CPU) PARSE=$(PARSE_CPU) LOG=$(LOG_CPU)"
	@echo "  OPT=$(OPT)"
	@echo "  CXXFLAGS=$(CXXFLAGS)"
