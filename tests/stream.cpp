// SPDX-License-Identifier: GPL-2.0-only
#include "../tools/scsi-tape.cpp"
#include <cassert>

// Exercise the same streaming loop used by both adapters. A tape file ends
// with one synchronous filemark, even when stdin ends on a record boundary.
struct FakeTape {
    std::vector<std::vector<uint8_t>> records;
    size_t next = 0;
    unsigned filemarks = 0, writes = 0;
    unsigned failWrite = 0;
    bool failMark = false, fixed = false;
    scsi_tape::Reply command(const uint8_t *cdb, uint8_t length, void *data = nullptr,
                             uint32_t count = 0, bool writing = false, uint32_t = 0) {
        assert(length == 6);
        scsi_tape::Reply r{};
        r.error = kIOReturnSuccess;
        r.service = kSCSIServiceResponse_TASK_COMPLETE;
        r.status = kSCSITaskStatus_GOOD;
        r.transferred = count;
        auto bytes = static_cast<uint8_t *>(data);
        switch (cdb[0]) {
        case 0: break;
        case 5: bytes[3] = 8; bytes[5] = 1; break;
        case 0x1a: bytes[3] = 8; bytes[11] = fixed ? 4 : 0; break;
        case 0x0a:
            assert(writing && cdb[1] == 0 && cdb[4] == count);
            if (++writes == failWrite) {
                r.status = kSCSITaskStatus_CHECK_CONDITION;
                break;
            }
            records.emplace_back(bytes, bytes + count);
            break;
        case 0x10:
            assert(!data && !count && !cdb[1] && !cdb[2] && !cdb[3] && cdb[4] == 1 && !cdb[5]);
            ++filemarks;
            if (failMark)
                r.status = kSCSITaskStatus_CHECK_CONDITION;
            break;
        case 0x08:
            assert(!writing && cdb[1] == unsigned(fixed) && cdb[4] == (fixed ? 1 : count));
            if (next == records.size()) {
                assert(filemarks);
                r.transferred = 0;
                r.status = kSCSITaskStatus_CHECK_CONDITION;
                r.parsed.valid = r.parsed.filemark = true;
                break;
            }
            r.transferred = records[next].size();
            assert(r.transferred <= count);
            memcpy(bytes, records[next++].data(), r.transferred);
            if (r.transferred != count) {
                r.status = kSCSITaskStatus_CHECK_CONDITION;
                r.parsed.valid = r.parsed.ili = r.parsed.informationValid = true;
                r.parsed.information = count - r.transferred;
            }
            break;
        default: assert(false);
        }
        return r;
    }
};

int main() {
    const std::vector<uint8_t> input{1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    FILE *source = tmpfile(), *restored = tmpfile();
    assert(source && restored && fwrite(input.data(), 1, input.size(), source) == input.size());
    assert(fflush(source) == 0 && dup2(fileno(source), STDIN_FILENO) == STDIN_FILENO);
    assert(dup2(fileno(restored), STDOUT_FILENO) == STDOUT_FILENO);
    FakeTape tape;
    rewind(source);
    assert(scsi_tape::stream(tape, true, 4, false) == 0);
    assert(tape.writes == 3 && tape.filemarks == 1 && tape.records.back().size() == 2);
    assert(scsi_tape::stream(tape, false, 8, true) == 0);
    rewind(restored);
    std::vector<uint8_t> bytes(16);
    assert(fread(bytes.data(), 1, bytes.size(), restored) == input.size());
    assert(std::equal(input.begin(), input.end(), bytes.begin()));

    FakeTape fixed;
    fixed.fixed = true;
    fixed.records = {{4, 3, 2, 1}};
    fixed.filemarks = 1;
    assert(scsi_tape::stream(fixed, false, 8, true) == 0 && fixed.next == 1);

    FakeTape failed;
    failed.failWrite = 2;
    rewind(source);
    assert(scsi_tape::stream(failed, true, 4, false) == 1);
    assert(failed.writes == 2 && failed.filemarks == 0);
    FakeTape empty;
    assert(lseek(STDIN_FILENO, 0, SEEK_END) >= 0);
    empty.failMark = true;
    assert(scsi_tape::stream(empty, true, 4, false) == 1);
    assert(empty.writes == 0 && empty.filemarks == 1);
    fclose(source);
    fclose(restored);
}
