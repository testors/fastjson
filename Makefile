CC ?= cc
CXX ?= c++
PREFIX ?= /usr/local
DESTDIR ?=
VERSION := 0.1.0
OPT_FLAGS ?= -O3 -DNDEBUG -march=native
CFLAGS := $(OPT_FLAGS) -std=c11 -Wall -Wextra
CXXFLAGS := $(OPT_FLAGS) -std=c++17 -Wall -Wextra

BUILD_DIR := build
LIB_BUILD_DIR := $(BUILD_DIR)/lib
BENCH_BUILD_DIR := $(BUILD_DIR)/bench
BENCH_BIN := bench/fj_bench
CLI_BIN := fj
LIB_STATIC := $(BUILD_DIR)/libfastjson.a
TEST_BIN := $(BUILD_DIR)/test_core
TEST_SAN_BIN := $(BUILD_DIR)/test_core_san
TEST_P2_BIN := $(BUILD_DIR)/test_phase2
TEST_P2_SAN_BIN := $(BUILD_DIR)/test_phase2_san
TEST_CONF_BIN := $(BUILD_DIR)/test_conformance_san
TEST_PORTABLE_CORE_BIN := $(BUILD_DIR)/test_core_nosimd_san
TEST_PORTABLE_P2_BIN := $(BUILD_DIR)/test_phase2_noposix_san
TEST_PORTABLE_CONF_BIN := $(BUILD_DIR)/test_conformance_nosimd_san
TEST_CPP_BIN := $(BUILD_DIR)/test_cpp_headers
TEST_FUZZ_BIN := $(BUILD_DIR)/test_fuzz_diff_san
CLI_SAN_BIN := $(BUILD_DIR)/fj_san
FUZZ_ITERS ?= 100000
BENCH_DATA_DIR ?= bench/data
BENCH_PRESET ?= default

# fastjson core sources
FJ_SRCS := src/fastjson.c src/fastjson_path.c src/fastjson_io.c
FJ_HDRS := include/fastjson.h include/fastjson_path.h include/fastjson_io.h src/fastjson_core_impl.h src/fastjson_num_impl.h src/fastjson_pow5_tab.h
FJ_OBJS := $(LIB_BUILD_DIR)/fastjson.o $(LIB_BUILD_DIR)/fastjson_path.o $(LIB_BUILD_DIR)/fastjson_io.o

# Auto-detect comparison libraries
HAS_SIMDJSON := $(shell pkg-config --exists simdjson 2>/dev/null && echo 1 || echo 0)
HAS_CJSON    := $(shell pkg-config --exists libcjson 2>/dev/null && echo 1 || echo 0)
HAS_NLOHMANN := $(shell pkg-config --exists nlohmann_json 2>/dev/null && echo 1 || echo 0)
HAS_YYJSON   := $(shell test -f bench/third_party/yyjson/yyjson.c && echo 1 || echo 0)
HAS_RAPIDJSON := $(shell test -f bench/third_party/rapidjson/include/rapidjson/document.h && echo 1 || echo 0)
ENABLE_FASTJSON ?= 1

BENCH_DEFINES :=
BENCH_INC := -Ibench -Iinclude
BENCH_LDFLAGS := -lm
BENCH_OBJS := $(BENCH_BUILD_DIR)/bench_main.o

ifeq ($(ENABLE_FASTJSON),1)
  BENCH_DEFINES += -DBENCH_HAS_FASTJSON
  BENCH_OBJS    += $(FJ_OBJS) $(BENCH_BUILD_DIR)/adapter_fastjson.o
endif

ifeq ($(HAS_SIMDJSON),1)
  BENCH_DEFINES += -DBENCH_HAS_SIMDJSON
  SIMDJSON_CFLAGS := $(shell pkg-config --cflags simdjson)
  SIMDJSON_LIBS   := $(shell pkg-config --libs simdjson)
  BENCH_LDFLAGS   += $(SIMDJSON_LIBS)
  BENCH_OBJS      += $(BENCH_BUILD_DIR)/adapter_simdjson.o
endif

ifeq ($(HAS_YYJSON),1)
  BENCH_DEFINES += -DBENCH_HAS_YYJSON
  BENCH_INC     += -Ibench/third_party/yyjson
  BENCH_OBJS    += $(BENCH_BUILD_DIR)/yyjson.o $(BENCH_BUILD_DIR)/adapter_yyjson.o
endif

ifeq ($(HAS_RAPIDJSON),1)
  BENCH_DEFINES += -DBENCH_HAS_RAPIDJSON
  RAPIDJSON_CFLAGS := -Ibench/third_party/rapidjson/include
  BENCH_OBJS    += $(BENCH_BUILD_DIR)/adapter_rapidjson.o
endif

ifeq ($(HAS_CJSON),1)
  BENCH_DEFINES += -DBENCH_HAS_CJSON
  CJSON_CFLAGS  := $(shell pkg-config --cflags libcjson)
  CJSON_LIBS    := $(shell pkg-config --libs libcjson)
  BENCH_LDFLAGS += $(CJSON_LIBS)
  BENCH_OBJS    += $(BENCH_BUILD_DIR)/adapter_cjson.o
endif

ifeq ($(HAS_NLOHMANN),1)
  BENCH_DEFINES += -DBENCH_HAS_NLOHMANN
  NLOHMANN_CFLAGS := $(shell pkg-config --cflags nlohmann_json)
  BENCH_OBJS    += $(BENCH_BUILD_DIR)/adapter_nlohmann.o
endif

.PHONY: all lib help test test-san test-portable test-cpp test-conformance test-cli test-fuzz check install uninstall bench-deps bench-data bench-data-quick bench-build bench bench-quick clean

all: lib $(CLI_BIN)

help:
	@echo "fastjson targets:"
	@echo "  make all               - Build libfastjson.a and fj CLI binary"
	@echo "  make fj                - Build fj CLI binary"
	@echo "  make lib               - Build static library ($(LIB_STATIC))"
	@echo "  make check             - Run full verification gate (san, portable, cpp, conformance, cli, fuzz)"
	@echo "  make test              - Build and run C11 unit tests (Layer 0/1/2)"
	@echo "  make test-san          - Build and run unit tests with ASan + UBSan"
	@echo "  make test-portable     - Build and run -DFJ_NO_SIMD portable C11 fallback (ASan+UBSan)"
	@echo "  make test-cpp          - Verify C++17 header compatibility and linkage"
	@echo "  make test-conformance  - Run nst/JSONTestSuite RFC 8259 conformance (ASan+UBSan)"
	@echo "  make test-cli          - Build and run fj CLI regression tests (ASan+UBSan)"
	@echo "  make test-fuzz         - Run yyjson differential fuzzer (FUZZ_ITERS=$(FUZZ_ITERS), ASan+UBSan)"
	@echo "  make install           - Install fj, libfastjson.a, headers, and fastjson.pc to PREFIX=$(PREFIX)"
	@echo "  make uninstall         - Remove installed files from PREFIX=$(PREFIX)"
	@echo "  make bench-deps        - Fetch vendored comparison libraries (yyjson, rapidjson)"
	@echo "  make bench-data        - Generate default benchmark datasets"
	@echo "  make bench-data-quick  - Generate quick/small benchmark datasets"
	@echo "  make bench-build       - Build benchmark binary ($(BENCH_BIN))"
	@echo "  make bench             - Build and run full benchmark suite"
	@echo "  make bench-quick       - Build and run quick benchmark suite"
	@echo "  make clean             - Remove build artifacts"

$(LIB_BUILD_DIR) $(BENCH_BUILD_DIR):
	@mkdir -p $@

# fastjson library objects
$(LIB_BUILD_DIR)/fastjson.o: src/fastjson.c $(FJ_HDRS) | $(LIB_BUILD_DIR)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(LIB_BUILD_DIR)/fastjson_path.o: src/fastjson_path.c include/fastjson.h include/fastjson_path.h | $(LIB_BUILD_DIR)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

$(LIB_BUILD_DIR)/fastjson_io.o: src/fastjson_io.c include/fastjson.h include/fastjson_io.h | $(LIB_BUILD_DIR)
	$(CC) $(CFLAGS) -Iinclude -c $< -o $@

lib: $(LIB_STATIC)

$(LIB_STATIC): $(FJ_OBJS) | $(BUILD_DIR)
	ar rcs $@ $(FJ_OBJS)

$(CLI_BIN): cli/fj_main.c $(FJ_OBJS) $(FJ_HDRS)
	$(CC) $(CFLAGS) -Iinclude cli/fj_main.c $(FJ_OBJS) -o $@

# Unit tests
test: $(FJ_OBJS) tests/test_core.c tests/test_phase2.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -Iinclude tests/test_core.c $(FJ_OBJS) -lm -o $(TEST_BIN)
	./$(TEST_BIN)
	$(CC) $(CFLAGS) -Iinclude tests/test_phase2.c $(FJ_OBJS) -o $(TEST_P2_BIN)
	./$(TEST_P2_BIN)

test-san: $(FJ_SRCS) $(FJ_HDRS) tests/test_core.c tests/test_phase2.c | $(BUILD_DIR)
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Iinclude tests/test_core.c $(FJ_SRCS) -lm -o $(TEST_SAN_BIN)
	./$(TEST_SAN_BIN)
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Iinclude tests/test_phase2.c $(FJ_SRCS) -o $(TEST_P2_SAN_BIN)
	./$(TEST_P2_SAN_BIN)

test-portable: $(FJ_SRCS) $(FJ_HDRS) tests/test_core.c tests/test_phase2.c tests/test_conformance.c | $(BUILD_DIR)
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -DFJ_NO_SIMD -DFJ_NO_POSIX_IO -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Iinclude tests/test_core.c $(FJ_SRCS) -lm -o $(TEST_PORTABLE_CORE_BIN)
	./$(TEST_PORTABLE_CORE_BIN)
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -DFJ_NO_SIMD -DFJ_NO_POSIX_IO -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Iinclude tests/test_phase2.c $(FJ_SRCS) -o $(TEST_PORTABLE_P2_BIN)
	./$(TEST_PORTABLE_P2_BIN)
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -DFJ_NO_SIMD -DFJ_NO_POSIX_IO -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Iinclude tests/test_conformance.c $(FJ_SRCS) -o $(TEST_PORTABLE_CONF_BIN)
	python3 tests/run_json_test_suite.py --bin $(TEST_PORTABLE_CONF_BIN)

test-cpp: $(LIB_STATIC) tests/test_cpp_headers.cpp $(FJ_HDRS) | $(BUILD_DIR)
	$(CXX) -O2 -std=c++17 -Wall -Wextra -Werror -Iinclude tests/test_cpp_headers.cpp $(LIB_STATIC) -o $(TEST_CPP_BIN)
	./$(TEST_CPP_BIN)

test-conformance: $(FJ_SRCS) $(FJ_HDRS) tests/test_conformance.c | $(BUILD_DIR)
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Iinclude tests/test_conformance.c $(FJ_SRCS) -o $(TEST_CONF_BIN)
	python3 tests/run_json_test_suite.py --bin $(TEST_CONF_BIN)

test-cli: $(FJ_SRCS) $(FJ_HDRS) cli/fj_main.c tests/test_cli.py | $(BUILD_DIR)
	$(CC) -O1 -g -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Iinclude cli/fj_main.c $(FJ_SRCS) -o $(CLI_SAN_BIN)
	python3 tests/test_cli.py --bin $(CLI_SAN_BIN)

test-fuzz: $(FJ_SRCS) $(FJ_HDRS) tests/test_fuzz_diff.c bench/third_party/yyjson/yyjson.c | $(BUILD_DIR)
	$(CC) -O2 -g -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer \
		-Iinclude -Ibench/third_party/yyjson tests/test_fuzz_diff.c $(FJ_SRCS) \
		bench/third_party/yyjson/yyjson.c -o $(TEST_FUZZ_BIN)
	./$(TEST_FUZZ_BIN) $(FUZZ_ITERS)

check: all test-san test-portable test-cpp test-conformance test-cli test-fuzz

install: all
	install -d "$(DESTDIR)$(PREFIX)/bin" "$(DESTDIR)$(PREFIX)/lib" "$(DESTDIR)$(PREFIX)/include" "$(DESTDIR)$(PREFIX)/lib/pkgconfig"
	install -m 755 $(CLI_BIN) "$(DESTDIR)$(PREFIX)/bin/$(CLI_BIN)"
	install -m 644 $(LIB_STATIC) "$(DESTDIR)$(PREFIX)/lib/libfastjson.a"
	install -m 644 include/fastjson.h include/fastjson_io.h include/fastjson_path.h "$(DESTDIR)$(PREFIX)/include/"
	printf 'prefix=%s\nexec_prefix=$${prefix}\nlibdir=$${exec_prefix}/lib\nincludedir=$${prefix}/include\n\nName: fastjson\nDescription: Zero-DOM C11 read-only JSON/JSONL scanner library\nVersion: %s\nLibs: -L$${libdir} -lfastjson\nCflags: -I$${includedir}\n' "$(PREFIX)" "$(VERSION)" > "$(DESTDIR)$(PREFIX)/lib/pkgconfig/fastjson.pc"

uninstall:
	rm -f "$(DESTDIR)$(PREFIX)/bin/$(CLI_BIN)"
	rm -f "$(DESTDIR)$(PREFIX)/lib/libfastjson.a"
	rm -f "$(DESTDIR)$(PREFIX)/include/fastjson.h" "$(DESTDIR)$(PREFIX)/include/fastjson_io.h" "$(DESTDIR)$(PREFIX)/include/fastjson_path.h"
	rm -f "$(DESTDIR)$(PREFIX)/lib/pkgconfig/fastjson.pc"

bench-deps:
	@bash bench/fetch_deps.sh

bench-data:
	@python3 bench/gen_datasets.py --out-dir $(BENCH_DATA_DIR) --preset $(BENCH_PRESET)

bench-data-quick:
	@python3 bench/gen_datasets.py --out-dir $(BENCH_DATA_DIR) --preset quick

$(BENCH_BUILD_DIR)/bench_main.o: bench/bench_main.c bench/bench_common.h | $(BENCH_BUILD_DIR)
	$(CC) $(CFLAGS) $(BENCH_INC) $(BENCH_DEFINES) -c $< -o $@

$(BENCH_BUILD_DIR)/adapter_fastjson.o: bench/adapters/adapter_fastjson.c bench/bench_common.h $(FJ_HDRS) | $(BENCH_BUILD_DIR)
	$(CC) $(CFLAGS) $(BENCH_INC) $(BENCH_DEFINES) -c $< -o $@

$(BENCH_BUILD_DIR)/adapter_simdjson.o: bench/adapters/adapter_simdjson.cpp bench/bench_common.h | $(BENCH_BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(BENCH_INC) $(SIMDJSON_CFLAGS) $(BENCH_DEFINES) -c $< -o $@

$(BENCH_BUILD_DIR)/yyjson.o: bench/third_party/yyjson/yyjson.c bench/third_party/yyjson/yyjson.h | $(BENCH_BUILD_DIR)
	$(CC) $(OPT_FLAGS) -std=c99 -Ibench/third_party/yyjson -c $< -o $@

$(BENCH_BUILD_DIR)/adapter_yyjson.o: bench/adapters/adapter_yyjson.c bench/bench_common.h bench/third_party/yyjson/yyjson.h | $(BENCH_BUILD_DIR)
	$(CC) $(CFLAGS) $(BENCH_INC) $(BENCH_DEFINES) -c $< -o $@

$(BENCH_BUILD_DIR)/adapter_rapidjson.o: bench/adapters/adapter_rapidjson.cpp bench/bench_common.h | $(BENCH_BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(BENCH_INC) $(RAPIDJSON_CFLAGS) $(BENCH_DEFINES) -c $< -o $@

$(BENCH_BUILD_DIR)/adapter_cjson.o: bench/adapters/adapter_cjson.c bench/bench_common.h | $(BENCH_BUILD_DIR)
	$(CC) $(CFLAGS) $(BENCH_INC) $(CJSON_CFLAGS) $(BENCH_DEFINES) -c $< -o $@

$(BENCH_BUILD_DIR)/adapter_nlohmann.o: bench/adapters/adapter_nlohmann.cpp bench/bench_common.h | $(BENCH_BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(BENCH_INC) $(NLOHMANN_CFLAGS) $(BENCH_DEFINES) -c $< -o $@

bench-build: $(BENCH_BIN)

$(BENCH_BIN): $(BENCH_OBJS)
	@echo "Linking $(BENCH_BIN) [fastjson=$(ENABLE_FASTJSON), simdjson=$(HAS_SIMDJSON), yyjson=$(HAS_YYJSON), rapidjson=$(HAS_RAPIDJSON), cjson=$(HAS_CJSON), nlohmann=$(HAS_NLOHMANN)]"
	$(CXX) $(OPT_FLAGS) -o $@ $(BENCH_OBJS) $(BENCH_LDFLAGS)

bench: bench-build
	@test -f $(BENCH_DATA_DIR)/dataset_meta.json || python3 bench/gen_datasets.py --out-dir $(BENCH_DATA_DIR) --preset $(BENCH_PRESET)
	@python3 bench/run_bench.py --bin $(BENCH_BIN) --data-dir $(BENCH_DATA_DIR) --with-jq

bench-quick: bench-build
	@python3 bench/gen_datasets.py --out-dir $(BENCH_DATA_DIR) --preset quick
	@python3 bench/run_bench.py --bin $(BENCH_BIN) --data-dir $(BENCH_DATA_DIR) --min-iters 3 --max-iters 15 --target-sec 0.20

clean:
	rm -rf $(BUILD_DIR) $(BENCH_BIN) $(CLI_BIN)
