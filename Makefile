# Makefile for memory-system
#
# MemorySystem.cpp is a single-file library. It contains a self-test
# that is compiled only when MEMORY_SYSTEM_SELF_TEST is defined.

CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra
TARGET   = memsys_test
SOURCE   = MemorySystem.cpp

.PHONY: all test clean

all: $(TARGET)

$(TARGET): $(SOURCE)
	$(CXX) $(CXXFLAGS) -DMEMORY_SYSTEM_SELF_TEST -o $(TARGET) $(SOURCE)

test: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET)
