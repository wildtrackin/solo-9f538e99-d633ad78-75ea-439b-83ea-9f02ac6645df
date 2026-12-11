# freeze-core 构建（g++ / C++17，零外部依赖）
CXX ?= g++
CXXFLAGS ?= -std=c++17 -O3 -Wall -Wextra -Wno-unused-parameter -pthread
LDFLAGS ?=

CORE_SRC := freeze_core.cpp
CLI_SRC  := cli.cpp
TEST_SRC := test_core.cpp

LIB      := build/libfreeze_core.so
CLI      := build/freeze-cli
TEST     := build/freeze-test

.PHONY: all lib cli test clean run-selftest

all: lib cli test

build:
	mkdir -p build

$(LIB): $(CORE_SRC) freeze_core.h json_min.hpp | build
	$(CXX) $(CXXFLAGS) -fPIC -shared -static-libgcc -static-libstdc++ -o $@ $(CORE_SRC)

$(CLI): $(CLI_SRC) $(CORE_SRC) freeze_core.h json_min.hpp | build
	$(CXX) $(CXXFLAGS) -static-libgcc -static-libstdc++ -o $@ $(CLI_SRC) $(CORE_SRC)

$(TEST): $(TEST_SRC) $(CORE_SRC) freeze_core.h | build
	$(CXX) $(CXXFLAGS) -O2 -o $@ $(TEST_SRC) $(CORE_SRC)

lib: $(LIB)
cli: $(CLI)
test: $(TEST)

run-selftest: $(CLI)
	./$(CLI) selftest

clean:
	rm -rf build
