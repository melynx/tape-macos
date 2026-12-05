CXX := xcrun clang++
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror
LDLIBS := -framework IOKit -framework CoreFoundation
SOURCES := tools/main.cpp tools/cli.cpp sas2308/tools/sas-tape.cpp tools/scsi-tape.cpp
HEADERS := tools/Tape.hpp sas2308/tools/Sense.hpp sas2308/driver/TapeCommands.hpp $(wildcard protocol/*.hpp)
.PHONY: all test
all: build/tape

build/tape: $(SOURCES) $(HEADERS) | build
	$(CXX) $(CXXFLAGS) -DTAPE_UNIFIED $(SOURCES) $(LDLIBS) -o $@

build:
	mkdir -p $@

build/routing-test: tests/routing.cpp tools/cli.cpp tools/Tape.hpp | build
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined tests/routing.cpp tools/cli.cpp $(LDLIBS) -o $@

build/stream-test: tests/stream.cpp tools/scsi-tape.cpp $(HEADERS) | build
	$(CXX) $(CXXFLAGS) -fsanitize=address,undefined $< $(LDLIBS) -o $@

test: build/tape build/routing-test build/stream-test
	build/stream-test
	build/routing-test
	$(MAKE) -C sas2308 test
	/bin/sh scripts/test.sh
