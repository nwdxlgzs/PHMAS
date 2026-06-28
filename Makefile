# PHMAS Makefile
# 支持 Linux / macOS / Windows (MinGW) 构建

CC       := gcc
AR       := ar
CFLAGS   := -std=c11 -Wall -Wextra -O2 -g
INCLUDES := -Iinclude/phmas -Iinclude -Isrc -Itests/common
LDFLAGS  :=

# 目标
LIB_STATIC := libphmas.a

# 测试二进制文件
TEST_BASIC      := test_basic
TEST_ENHANCED   := test_enhanced
TEST_CONCURRENT := test_concurrent
TEST_OOM        := test_oom
TEST_HUGEPAGE   := test_hugepage
TEST_BENCH      := test_bench
TEST_K3_STRESS  := test_k3_stress

# 源文件
SRCS := src/phmas.c \
        src/mmap.c \
        src/slab.c \
        src/large.c \
        src/steal.c

# 测试源文件
TEST_BASIC_SRC      := tests/basic/basic_suite.c
TEST_ENHANCED_SRC   := tests/enhanced/enhanced_suite.c
TEST_CONCURRENT_SRC := tests/concurrent/concurrent_suite.c
TEST_OOM_SRC        := tests/oom/oom_suite.c
TEST_HUGEPAGE_SRC   := tests/hugepage/hugepage_suite.c
TEST_BENCH_SRC      := tests/bench/bench_suite.c
TEST_K3_STRESS_SRC  := tests/stress/k3_stress.c

# 平台源文件
PLATFORM_SRC :=

UNAME_S := $(shell uname -s 2>/dev/null || echo Windows)
# L7 修复: 明确检测 Windows (MINGW*/MSYS*/CYGWIN*) vs 其他 Unix。
# 原代码将非 Linux/Darwin 全部当作 Windows → FreeBSD/Solaris 误链 -lws2_32。
ifneq (,$(findstring MINGW,$(UNAME_S)))
    PLATFORM_SRC := src/platform_windows.c
    LDFLAGS += -lpthread
else ifneq (,$(findstring MSYS,$(UNAME_S)))
    PLATFORM_SRC := src/platform_windows.c
    LDFLAGS += -lpthread
else ifneq (,$(findstring CYGWIN,$(UNAME_S)))
    PLATFORM_SRC := src/platform_windows.c
    LDFLAGS += -lpthread
else ifeq ($(UNAME_S),Linux)
    PLATFORM_SRC := src/platform_posix.c
    LDFLAGS += -lpthread
else ifeq ($(UNAME_S),Darwin)
    PLATFORM_SRC := src/platform_posix.c
    LDFLAGS += -lpthread
else ifeq ($(UNAME_S),Windows)
    PLATFORM_SRC := src/platform_windows.c
    LDFLAGS += -lpthread
else
    # 未知 Unix (FreeBSD, Solaris, etc.): 使用 generic 回退
    PLATFORM_SRC := src/platform_generic.c
    LDFLAGS += -lpthread
endif

# 若不存在 POSIX/Windows 平台，使用 generic
# L7 修复: 仅当 PLATFORM_SRC 确实为空时回退 (非 Linux/Darwin 非 Windows)
ifeq ($(PLATFORM_SRC),)
    PLATFORM_SRC := src/platform_generic.c
endif

OBJS := $(SRCS:.c=.o) $(PLATFORM_SRC:.c=.o)

# macOS 额外兼容标志
ifeq ($(UNAME_S),Darwin)
    CFLAGS += -D_DARWIN_C_SOURCE
endif

.PHONY: all clean test test-basic test-enhanced test-concurrent \
        test-oom test-hugepage test-bench test-k3-stress test-all \
        asan valgrind

all: $(LIB_STATIC)

lib: $(LIB_STATIC)

$(LIB_STATIC): $(OBJS)
	$(AR) rcs $@ $^

%.o: %.c
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

# --- 基础测试 ---
$(TEST_BASIC): $(LIB_STATIC) $(TEST_BASIC_SRC) tests/common/test_common.h
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $(TEST_BASIC_SRC) -L. -lphmas $(LDFLAGS)

test-basic: $(TEST_BASIC)
	./$(TEST_BASIC)

# --- 增强测试 ---
$(TEST_ENHANCED): $(LIB_STATIC) $(TEST_ENHANCED_SRC) tests/common/test_common.h
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $(TEST_ENHANCED_SRC) -L. -lphmas $(LDFLAGS)

test-enhanced: $(TEST_ENHANCED)
	./$(TEST_ENHANCED)

# --- T1: 并发压力测试 ---
$(TEST_CONCURRENT): $(LIB_STATIC) $(TEST_CONCURRENT_SRC) tests/common/test_common.h
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $(TEST_CONCURRENT_SRC) -L. -lphmas $(LDFLAGS)

test-concurrent: $(TEST_CONCURRENT)
	./$(TEST_CONCURRENT)

# --- T2: OOM 渗透测试 ---
$(TEST_OOM): $(LIB_STATIC) $(TEST_OOM_SRC) tests/common/test_common.h
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $(TEST_OOM_SRC) -L. -lphmas $(LDFLAGS)

test-oom: $(TEST_OOM)
	./$(TEST_OOM)

# --- T3: 大页边界测试 ---
$(TEST_HUGEPAGE): $(LIB_STATIC) $(TEST_HUGEPAGE_SRC) tests/common/test_common.h
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $(TEST_HUGEPAGE_SRC) -L. -lphmas $(LDFLAGS)

test-hugepage: $(TEST_HUGEPAGE)
	./$(TEST_HUGEPAGE)

# --- T4: 性能基准 ---
$(TEST_BENCH): $(LIB_STATIC) $(TEST_BENCH_SRC) tests/common/test_common.h
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $(TEST_BENCH_SRC) -L. -lphmas $(LDFLAGS)

test-bench: $(TEST_BENCH)
	./$(TEST_BENCH)

# --- T5: K3 压力测试 (L5: 添加 Makefile 构建目标) ---
$(TEST_K3_STRESS): $(LIB_STATIC) $(TEST_K3_STRESS_SRC) tests/common/test_common.h
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $(TEST_K3_STRESS_SRC) -L. -lphmas $(LDFLAGS)

test-k3-stress: $(TEST_K3_STRESS)
	./$(TEST_K3_STRESS)

# --- 全部测试 ---
test: test-basic test-enhanced

test-all: test-basic test-enhanced test-concurrent test-oom test-hugepage test-bench test-k3-stress

# --- ASAN 构建 (L6: AddressSanitizer) ---
# M6 修复: 运行全部测试，不止 test-basic
asan: clean
	$(MAKE) all CFLAGS="$(CFLAGS) -fsanitize=address -DPHMAS_USE_ASAN -O1" LDFLAGS="$(LDFLAGS) -fsanitize=address"
	$(MAKE) test-all CFLAGS="$(CFLAGS) -fsanitize=address -DPHMAS_USE_ASAN -O1" LDFLAGS="$(LDFLAGS) -fsanitize=address"

# --- Valgrind 构建 (L6) ---
# H10 修复: 实际调用 valgrind 运行测试，不是裸执行二进制
valgrind: clean
	$(MAKE) all CFLAGS="$(CFLAGS) -DPHMAS_USE_VALGRIND -O0 -g" LDFLAGS="$(LDFLAGS)"
	$(MAKE) $(TEST_BASIC) CFLAGS="$(CFLAGS) -DPHMAS_USE_VALGRIND -O0 -g" LDFLAGS="$(LDFLAGS)"
	valgrind --leak-check=full --error-exitcode=1 ./$(TEST_BASIC)

# --- 清理 ---
clean:
	rm -f src/*.o $(LIB_STATIC) \
	      $(TEST_BASIC) $(TEST_ENHANCED) \
	      $(TEST_CONCURRENT) $(TEST_OOM) \
	      $(TEST_HUGEPAGE) $(TEST_BENCH) $(TEST_K3_STRESS) \
	      $(TEST_BASIC).exe $(TEST_ENHANCED).exe \
	      $(TEST_CONCURRENT).exe $(TEST_OOM).exe \
	      $(TEST_HUGEPAGE).exe $(TEST_BENCH).exe $(TEST_K3_STRESS).exe

# 向后兼容: 旧的 test_phmas 目标
test_phmas: $(TEST_BASIC)
	./$(TEST_BASIC)

# 依赖生成
depend:
	$(CC) $(CFLAGS) $(INCLUDES) -MM $(SRCS) $(PLATFORM_SRC) \
	      $(TEST_BASIC_SRC) $(TEST_ENHANCED_SRC) \
	      $(TEST_CONCURRENT_SRC) $(TEST_OOM_SRC) \
	      $(TEST_HUGEPAGE_SRC) $(TEST_BENCH_SRC) $(TEST_K3_STRESS_SRC) > .depend

-include .depend
