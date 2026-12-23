CXX ?= g++
CXXFLAGS := -std=c++20 -O3 -Wall -Wextra -Icpp/include

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    LIB_EXT := dylib
    SHARED_FLAG := -dynamiclib
else
    LIB_EXT := so
    SHARED_FLAG := -shared -fPIC
endif

all: build/liblob_engine.$(LIB_EXT) build/lob_tests build/lob_bench build/lob_replay

build:
	mkdir -p build

build/liblob_engine.$(LIB_EXT): cpp/src/c_api.cpp cpp/include/apex_lob/order_book.hpp cpp/include/apex_lob/types.hpp | build
	$(CXX) $(CXXFLAGS) $(SHARED_FLAG) cpp/src/c_api.cpp -o $@

build/lob_tests: cpp/tests/test_lob.cpp cpp/include/apex_lob/order_book.hpp cpp/include/apex_lob/flat_order_book.hpp cpp/include/apex_lob/latency_sim.hpp cpp/include/apex_lob/types.hpp | build
	$(CXX) $(CXXFLAGS) cpp/tests/test_lob.cpp -o $@

build/lob_bench: cpp/bench/bench_lob.cpp cpp/include/apex_lob/order_book.hpp cpp/include/apex_lob/flat_order_book.hpp cpp/include/apex_lob/types.hpp | build
	$(CXX) $(CXXFLAGS) cpp/bench/bench_lob.cpp -o $@

build/lob_replay: cpp/bench/replay_latency.cpp cpp/include/apex_lob/latency_sim.hpp cpp/include/apex_lob/types.hpp | build
	$(CXX) $(CXXFLAGS) cpp/bench/replay_latency.cpp -o $@

test: all
	./build/lob_tests
	PYTHONPATH=python python3 -m unittest discover -s python/tests -v

bench: build/lob_bench
	./build/lob_bench

clean:
	rm -rf build
