CXX := xcrun clang++
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror
TESTFLAGS := $(CXXFLAGS) -fsanitize=address,undefined
XCODE := xcodebuild -project SAS2308Driver.xcodeproj -scheme SAS2308DriverApp -configuration Debug

.PHONY: all test extension
all: build/sas-tape extension

build:
	mkdir -p build

build/sas-tape: tools/sas-tape.cpp ../tools/scsi-tape.cpp ../tools/Tape.hpp $(wildcard ../protocol/*.hpp) tools/Sense.hpp driver/TapeCommands.hpp | build
	$(CXX) $(CXXFLAGS) $< ../tools/scsi-tape.cpp -framework IOKit -framework CoreFoundation -o $@

build/handshake-test: tests/handshake.cpp driver/MPI2.hpp | build
	$(CXX) $(TESTFLAGS) $< -o $@

build/transport-test: tests/transport.cpp driver/Transport.hpp driver/MPI2.hpp driver/TapeCommands.hpp driver/TaskManagement.hpp | build
	$(CXX) $(TESTFLAGS) $< -o $@

test: build/handshake-test build/transport-test
	build/handshake-test
	build/transport-test

extension:
	$(XCODE) -derivedDataPath build CODE_SIGNING_ALLOWED=NO build

build/disconnect-load: tests/disconnect-load.cpp tools/sas-tape.cpp tools/Sense.hpp driver/TapeCommands.hpp ../tools/Tape.hpp | build
	$(CXX) $(CXXFLAGS) $< -framework IOKit -framework CoreFoundation -o $@
