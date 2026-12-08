# ============================================================================
# MiniSwitch-C: 100% 纯 C 语言 Linux 多进程 L2/L3 软交换机完整构建系统
# 涵盖考点: 静态/动态库编译 (-fPIC -shared)、rpath 运行时库寻址、自动头文件依赖 (-MMD -MP)
# ============================================================================

CC      := gcc
CFLAGS  := -std=gnu11 -Wall -Wextra -Werror -g -O0 -Iinclude -MMD -MP
LDFLAGS := -lpthread -lrt

# 开启 AddressSanitizer + UndefinedBehaviorSanitizer: make test ASAN=1
ifeq ($(ASAN),1)
    CFLAGS  += -fsanitize=address,undefined -fno-omit-frame-pointer
    LDFLAGS += -fsanitize=address,undefined
endif

BUILD_DIR := build
OBJ_DIR   := $(BUILD_DIR)/obj
BIN_DIR   := $(BUILD_DIR)/bin
LIB_DIR   := $(BUILD_DIR)/lib

# 1. 公共基础模块
COMMON_SRCS := src/common/net_utils.c src/common/ipc_shm.c
COMMON_OBJS := $(patsubst src/%.c,$(OBJ_DIR)/%.o,$(COMMON_SRCS))

# 2. SAI 纯 C 硬件抽象层动态链接库 (libsai_vswitch.so)
SAI_LIB     := $(LIB_DIR)/libsai_vswitch.so
SAI_OBJS    := $(OBJ_DIR)/sai/sai_vswitch.pic.o $(OBJ_DIR)/common/ipc_shm.pic.o

# 3. 数据转发面核心模块与主程序 (sw_dataplane)
DP_CORE_SRCS := src/dataplane/port.c src/dataplane/vlan.c src/dataplane/fdb.c src/dataplane/l3.c
DP_CORE_OBJS := $(patsubst src/%.c,$(OBJ_DIR)/%.o,$(DP_CORE_SRCS))
DP_MAIN_OBJ  := $(OBJ_DIR)/dataplane/main.o
DP_BIN       := $(BIN_DIR)/sw_dataplane

# 4. 控制面守护进程 (sw_ctrlplane，动态链接 libsai_vswitch.so)
CTRL_OBJ    := $(OBJ_DIR)/ctrlplane/ctrl_main.o
CTRL_BIN    := $(BIN_DIR)/sw_ctrlplane

# 5. 北向命令行工具 (sw_cli)
CLI_OBJ     := $(OBJ_DIR)/cli/cli_main.o
CLI_BIN     := $(BIN_DIR)/sw_cli

# 6. 多进程主控守护进程 (sw_master)
MASTER_OBJ  := $(OBJ_DIR)/master/master_main.o
MASTER_BIN  := $(BIN_DIR)/sw_master

# 7. 单元测试与二三层核心集成测试
TEST1_OBJ   := $(OBJ_DIR)/tests/test_c_basics.o
TEST1_BIN   := $(BIN_DIR)/test_c_basics
TEST2_OBJ   := $(OBJ_DIR)/tests/test_switch_core.o
TEST2_BIN   := $(BIN_DIR)/test_switch_core

ALL_BINS    := $(SAI_LIB) $(DP_BIN) $(CTRL_BIN) $(CLI_BIN) $(MASTER_BIN) $(TEST1_BIN) $(TEST2_BIN)

.PHONY: all test clean

all: $(ALL_BINS)

# 编译位置无关代码 (-fPIC) 并生成共享库 .so
$(OBJ_DIR)/%.pic.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fPIC -c $< -o $@

$(SAI_LIB): $(SAI_OBJS)
	@mkdir -p $(LIB_DIR)
	$(CC) -shared $^ -o $@ $(LDFLAGS)

# 链接四个核心进程
$(DP_BIN): $(COMMON_OBJS) $(DP_CORE_OBJS) $(DP_MAIN_OBJ)
	@mkdir -p $(BIN_DIR)
	$(CC) $^ -o $@ $(LDFLAGS)

$(CTRL_BIN): $(CTRL_OBJ) $(COMMON_OBJS) $(SAI_LIB)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CTRL_OBJ) $(COMMON_OBJS) -o $@ -L$(LIB_DIR) -lsai_vswitch -Wl,-rpath,'$$ORIGIN/../lib' $(LDFLAGS)

$(CLI_BIN): $(CLI_OBJ)
	@mkdir -p $(BIN_DIR)
	$(CC) $^ -o $@ $(LDFLAGS)

$(MASTER_BIN): $(MASTER_OBJ)
	@mkdir -p $(BIN_DIR)
	$(CC) $^ -o $@ $(LDFLAGS)

# 链接两个测试套件
$(TEST1_BIN): $(COMMON_OBJS) $(TEST1_OBJ)
	@mkdir -p $(BIN_DIR)
	$(CC) $^ -o $@ $(LDFLAGS)

$(TEST2_BIN): $(COMMON_OBJS) $(DP_CORE_OBJS) $(TEST2_OBJ) $(SAI_LIB)
	@mkdir -p $(BIN_DIR)
	$(CC) $(COMMON_OBJS) $(DP_CORE_OBJS) $(TEST2_OBJ) -o $@ -L$(LIB_DIR) -lsai_vswitch -Wl,-rpath,'$$ORIGIN/../lib' $(LDFLAGS)

# 通用 .o 编译规则
$(OBJ_DIR)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/tests/%.o: tests/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

test: $(TEST1_BIN) $(TEST2_BIN)
	./$(TEST1_BIN)
	./$(TEST2_BIN)

clean:
	rm -rf $(BUILD_DIR)

ALL_DEPS := $(COMMON_OBJS:.o=.d) $(SAI_OBJS:.o=.d) $(DP_CORE_OBJS:.o=.d) \
            $(DP_MAIN_OBJ:.o=.d) $(CTRL_OBJ:.o=.d) $(CLI_OBJ:.o=.d) \
            $(MASTER_OBJ:.o=.d) $(TEST1_OBJ:.o=.d) $(TEST2_OBJ:.o=.d)
-include $(ALL_DEPS)
