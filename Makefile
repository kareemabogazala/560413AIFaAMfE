CXX      ?= c++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -O2

BUILD := build
LIB   := src/function_table.cpp src/registry.cpp
HDRS  := src/function_table.h src/registry.h
BIN   := $(BUILD)/table_demo
TESTS := $(BUILD)/scale_tests

all: $(BIN) $(TESTS)

$(BIN): $(LIB) src/main.cpp $(HDRS)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -Isrc $(LIB) src/main.cpp -o $@

$(TESTS): $(LIB) test/scale_tests.cpp $(HDRS)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -Isrc $(LIB) test/scale_tests.cpp -o $@

run: $(BIN)
	./$(BIN) data/functions.db

# 10000 functions, 10 calls each. Override: make test ARGS="100000 5"
test: $(TESTS)
	./$(TESTS) $(ARGS)

clean:
	rm -rf $(BUILD)

.PHONY: all run test clean
