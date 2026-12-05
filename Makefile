# MyRedis Build System (C++17 + GNU Make)
# Targets:
#   make            - Build build/myredis-server and build/myredis-cli
#   make test       - Build and run build/unit_tests (GoogleTest)
#   make asan-test  - Build build/myredis-server-asan and run build/unit_tests_asan (ASan + UBSan)
#   make clean      - Remove build/ directory

CXX ?= g++

EXTRA_CXXFLAGS ?=
BASE_CXXFLAGS := -std=c++17 -Wall -Wextra -Wpedantic -Isrc $(EXTRA_CXXFLAGS)
CXXFLAGS      ?= -O2 -g
CXXFLAGS      := $(BASE_CXXFLAGS) $(CXXFLAGS)

ASAN_FLAGS    := -fsanitize=address,undefined -fno-omit-frame-pointer
ASAN_CXXFLAGS := $(BASE_CXXFLAGS) -O1 -g $(ASAN_FLAGS)

DEPFLAGS      := -MMD -MP
LDFLAGS       ?= -pthread
ASAN_LDFLAGS  := $(LDFLAGS) $(ASAN_FLAGS)

GTEST_CFLAGS  := $(shell pkg-config --cflags gtest_main 2>/dev/null)
GTEST_LIBS    := $(shell pkg-config --libs gtest_main 2>/dev/null)
ifeq ($(strip $(GTEST_LIBS)),)
  GTEST_LIBS  := -lgtest_main -lgtest -pthread
endif

BUILD_DIR     := build
OBJ_DIR       := $(BUILD_DIR)/obj
OBJ_ASAN_DIR  := $(BUILD_DIR)/obj_asan

# Source discovery (safe even if some directories do not exist yet)
COMMON_SRCS   := $(wildcard src/common/*.cpp)
PROTOCOL_SRCS := $(wildcard src/protocol/*.cpp)
NET_SRCS      := $(wildcard src/net/*.cpp)
TEST_SRCS     := $(wildcard tests/test_*.cpp)

SERVER_MAIN   := src/server_main.cpp
CLIENT_MAIN   := src/client_main.cpp

SERVER_SRCS   := $(COMMON_SRCS) $(PROTOCOL_SRCS) $(NET_SRCS) $(SERVER_MAIN)
CLI_SRCS      := $(COMMON_SRCS) $(PROTOCOL_SRCS) $(CLIENT_MAIN)
UT_SRCS       := $(TEST_SRCS) $(COMMON_SRCS) $(PROTOCOL_SRCS) $(NET_SRCS)

# Object files (normal vs ASan/UBSan kept strictly separate)
SERVER_OBJS      := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(SERVER_SRCS))
CLI_OBJS         := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(CLI_SRCS))
UT_OBJS          := $(patsubst %.cpp,$(OBJ_DIR)/%.o,$(UT_SRCS))

SERVER_ASAN_OBJS := $(patsubst %.cpp,$(OBJ_ASAN_DIR)/%.o,$(SERVER_SRCS))
UT_ASAN_OBJS     := $(patsubst %.cpp,$(OBJ_ASAN_DIR)/%.o,$(UT_SRCS))

# Output binaries
SERVER_BIN          := $(BUILD_DIR)/myredis-server
CLI_BIN             := $(BUILD_DIR)/myredis-cli
UNIT_TESTS_BIN      := $(BUILD_DIR)/unit_tests
SERVER_ASAN_BIN     := $(BUILD_DIR)/myredis-server-asan
UNIT_TESTS_ASAN_BIN := $(BUILD_DIR)/unit_tests_asan

ALL_OBJS := $(sort $(SERVER_OBJS) $(CLI_OBJS) $(UT_OBJS) $(SERVER_ASAN_OBJS) $(UT_ASAN_OBJS))
DEPS     := $(ALL_OBJS:.o=.d)

.PHONY: all test asan-test clean

all: $(SERVER_BIN) $(CLI_BIN)

$(SERVER_BIN): $(SERVER_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(CLI_BIN): $(CLI_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(UNIT_TESTS_BIN): $(UT_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) $(GTEST_LIBS)

$(SERVER_ASAN_BIN): $(SERVER_ASAN_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(ASAN_CXXFLAGS) $^ -o $@ $(ASAN_LDFLAGS)

$(UNIT_TESTS_ASAN_BIN): $(UT_ASAN_OBJS)
	@mkdir -p $(dir $@)
	$(CXX) $(ASAN_CXXFLAGS) $^ -o $@ $(ASAN_LDFLAGS) $(GTEST_LIBS)

# Compile rules (normal)
$(OBJ_DIR)/src/%.o: src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(OBJ_DIR)/tests/%.o: tests/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(GTEST_CFLAGS) $(DEPFLAGS) -c $< -o $@

# Compile rules (ASan + UBSan)
$(OBJ_ASAN_DIR)/src/%.o: src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(ASAN_CXXFLAGS) $(DEPFLAGS) -c $< -o $@

$(OBJ_ASAN_DIR)/tests/%.o: tests/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(ASAN_CXXFLAGS) $(GTEST_CFLAGS) $(DEPFLAGS) -c $< -o $@

test: $(UNIT_TESTS_BIN)
	./$(UNIT_TESTS_BIN)

asan-test: $(UNIT_TESTS_ASAN_BIN) $(SERVER_ASAN_BIN)
	./$(UNIT_TESTS_ASAN_BIN)

clean:
	rm -rf $(BUILD_DIR)

-include $(DEPS)
