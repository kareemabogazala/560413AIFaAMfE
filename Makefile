CXX      ?= c++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -O2

BUILD := build
SRC   := src/function_table.cpp src/registry.cpp src/main.cpp
BIN   := $(BUILD)/table_demo

all: $(BIN)

$(BIN): $(SRC) src/function_table.h src/registry.h
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -Isrc $(SRC) -o $@

run: $(BIN)
	./$(BIN) data/functions.db

clean:
	rm -rf $(BUILD)

.PHONY: all run clean
