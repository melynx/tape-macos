// SPDX-License-Identifier: GPL-2.0-only
#include "Tape.hpp"

int main(int argc, char **argv) {
    return scsi_tape::run(argc, argv, IO_OBJECT_NULL, Adapter::qle2560);
}
