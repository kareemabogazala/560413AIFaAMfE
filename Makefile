CXX      ?= c++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -O2

BUILD := build
LIB   := src/function_table.cpp src/registry.cpp src/pipeline.cpp
HDRS  := src/function_table.h src/registry.h src/pipeline.h
BIN   := $(BUILD)/table_demo
TESTS := $(BUILD)/scale_tests $(BUILD)/pipeline_tests

all: $(BIN) $(TESTS)

$(BIN): $(LIB) src/main.cpp $(HDRS)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -Isrc $(LIB) src/main.cpp -o $@

$(BUILD)/scale_tests: $(LIB) test/scale_tests.cpp $(HDRS)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -Isrc $(LIB) test/scale_tests.cpp -o $@

$(BUILD)/pipeline_tests: $(LIB) test/pipeline_tests.cpp $(HDRS)
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -Isrc $(LIB) test/pipeline_tests.cpp -o $@

run: $(BIN)
	./$(BIN) data/functions.db --rules data/pipeline.db

# Correctness first, then scale. Override the sizes with
#   make test ARGS="100000 5 20000"
test: $(TESTS)
	./$(BUILD)/pipeline_tests
	./$(BUILD)/scale_tests $(ARGS)

clean:
	rm -rf $(BUILD)

.PHONY: all run test clean
