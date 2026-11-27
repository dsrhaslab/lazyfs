/*
 * Single-threaded test to exercise lazyfs "torn-op" faults.
 *
 * A write is split into parts and only selected parts are persisted to the
 * backing filesystem. LazyFS is expected to crash after the current system
 * call (return=true), so the test verifies the on-disk state by reading the
 * backing root directory directly.
 */

#include <argparse/argparse.hpp>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "lfscheck/utils.hpp"

using namespace std;

const size_t PAGE_SIZE = 4096;

vector<int> parse_int_list(const string& s) {
    vector<int> result;
    size_t start = 0;
    size_t end = s.find(',');

    while (end != string::npos) {
        result.push_back(stoi(s.substr(start, end - start)));
        start = end + 1;
        end = s.find(',', start);
    }
    result.push_back(stoi(s.substr(start)));

    return result;
}

/**
 * @brief Compute the byte ranges for each part of a split write.
 *
 * @param total_size Total write size.
 * @param parts Number of equal-sized parts.
 * @param parts_bytes Optional custom byte sizes for each part.
 * @return Vector of (offset, size) pairs for each part (1-indexed).
 */
vector<pair<size_t, size_t>> compute_part_ranges(size_t total_size,
                                                 int parts,
                                                 const vector<int>& parts_bytes) {
    vector<pair<size_t, size_t>> ranges;

    if (!parts_bytes.empty()) {
        size_t offset = 0;
        for (int bytes : parts_bytes) {
            ranges.push_back({offset, (size_t)bytes});
            offset += bytes;
        }
    } else {
        size_t part_size = total_size / (size_t)parts;
        size_t extra = total_size % (size_t)parts;
        size_t offset = 0;
        for (int i = 0; i < parts; i++) {
            size_t size = part_size + (i == parts - 1 ? extra : 0);
            ranges.push_back({offset, size});
            offset += size;
        }
    }

    return ranges;
}

bool check_persisted_parts(const string& root_path,
                           const char* expected_buffer,
                           size_t total_size,
                           const vector<int>& persist,
                           const vector<pair<size_t, size_t>>& ranges) {
    if (!filesystem::exists(root_path)) {
        if (persist.empty()) {
            return true;
        }
        cerr << "expected file does not exist on disk: " << root_path << endl;
        return false;
    }

    char* read_buffer = new char[total_size];
    if (!lfscheck::read_file(root_path, read_buffer, total_size)) {
        delete[] read_buffer;
        return false;
    }

    bool ok = true;

    // Verify persisted parts match the expected buffer.
    for (int p : persist) {
        if (p < 1 || p > (int)ranges.size()) {
            cerr << "invalid persist part index: " << p << endl;
            ok = false;
            continue;
        }
        auto [offset, size] = ranges[p - 1];
        if (memcmp(expected_buffer + offset, read_buffer + offset, size) != 0) {
            cerr << "persisted part " << p << " (offset=" << offset << ", size=" << size
                 << ") does not match expected data" << endl;
            ok = false;
        }
    }

    // For parts that are not persisted, we expect zeros (uninitialized on disk).
    // We only check this when the file did not exist before or was truncated.
    for (size_t i = 0; i < ranges.size(); i++) {
        if (find(persist.begin(), persist.end(), (int)i + 1) != persist.end()) continue;

        auto [offset, size] = ranges[i];
        for (size_t j = 0; j < size; j++) {
            if (read_buffer[offset + j] != 0) {
                cerr << "non-persisted part " << (i + 1) << " (offset=" << offset
                     << ") contains non-zero byte at relative offset " << j << endl;
                ok = false;
                break;
            }
        }
    }

    delete[] read_buffer;
    return ok;
}

// ---------------------------------------

int main(int argc, char** argv) {
    argparse::ArgumentParser ap("test_torn_op");

    ap.add_argument("-f", "--fifo").required().help("lazyfs FIFO path");
    ap.add_argument("-m", "--mount").required().help("lazyfs mount point");
    ap.add_argument("-r", "--root").required().help("lazyfs backing root directory");
    ap.add_argument("-p", "--path").required().help("relative path of test file to create");
    ap.add_argument("-z", "--size").required().help("total size of the write in bytes").scan<'i', int>();
    ap.add_argument("--parts")
        .default_value(string("none"))
        .help("number of equal-sized parts to split the write");
    ap.add_argument("--parts-bytes")
        .default_value(string("none"))
        .help("comma-separated list of custom part byte sizes");
    ap.add_argument("--persist")
        .required()
        .help("comma-separated list of 1-indexed parts to persist (e.g., 1,3)");
    ap.add_argument("--return")
        .default_value(string("true"))
        .help("true to let the system call return before crashing; false to crash immediately");

    try {
        ap.parse_args(argc, argv);
    } catch (const std::runtime_error& err) {
        cerr << err.what() << endl;
        cerr << ap;
        return 1;
    }

    string fifo = ap.get<string>("--fifo");
    string mount = ap.get<string>("--mount");
    string root = ap.get<string>("--root");
    string rel_path = ap.get<string>("--path");
    size_t total_size = (size_t)ap.get<int>("--size");
    string parts_str = ap.get<string>("--parts");
    string parts_bytes_str = ap.get<string>("--parts-bytes");
    string persist_str = ap.get<string>("--persist");
    string ret_str = ap.get<string>("--return");

    if (parts_str == "none" && parts_bytes_str == "none") {
        cerr << "either --parts or --parts-bytes must be specified" << endl;
        return 1;
    }

    if (ret_str != "true") {
        cerr << "warning: return=false will crash LazyFS before the write syscall returns; "
             << "the test will hang. Use return=true." << endl;
        return 1;
    }

    vector<int> persist = parse_int_list(persist_str);
    vector<int> parts_bytes;
    int parts = -1;

    if (parts_bytes_str != "none") {
        parts_bytes = parse_int_list(parts_bytes_str);
    } else {
        parts = stoi(parts_str);
    }

    string mount_path = filesystem::absolute(mount + "/" + rel_path).string();
    string root_path = filesystem::absolute(root + "/" + rel_path).string();

    // Ensure the root directory exists.
    filesystem::create_directories(filesystem::path(root_path).parent_path());

    cout << "creating test file: " << mount_path << " (" << total_size << " bytes)" << endl;

    int fd = open(mount_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) {
        perror("open create");
        return 1;
    }

    // Build the torn-op command. LazyFS matches faults by the backing root path.
    string command = "lazyfs::torn-op::file=" + root_path + "::persist=" + persist_str +
                     "::return=" + ret_str;
    if (parts_str != "none") {
        command += "::parts=" + parts_str;
    } else {
        command += "::parts_bytes=" + parts_bytes_str;
    }

    cout << "sending command to FIFO " << fifo << ": " << command << endl;

    if (!lfscheck::send_fifo_command(fifo, command)) {
        cerr << "failed to send torn-op command" << endl;
        close(fd);
        return 1;
    }

    cout << "fault command sent, waiting for LazyFS to register it..." << endl;
    std::this_thread::sleep_for(std::chrono::seconds(1));

    // Fill the expected buffer and write the pattern.
    char* expected_buffer = new char[total_size];
    int written = lfscheck::write_pattern(fd, expected_buffer, total_size, PAGE_SIZE);

    // With return=true, LazyFS may crash before the write syscall returns, so the
    // syscall can fail with ECONNABORTED. The fault injection still persists the
    // selected parts before crashing, so we continue to verify the on-disk state.
    if (written < 0) {
        cerr << "write syscall failed (errno=" << errno
             << "): LazyFS likely crashed during the write" << endl;
    } else if ((size_t)written != total_size) {
        cerr << "warning: partial write (written=" << written << ")" << endl;
    }

    cout << "waiting for LazyFS to process/crash..." << endl;
    std::this_thread::sleep_for(std::chrono::seconds(2));

    close(fd);

    auto ranges = compute_part_ranges(total_size, parts, parts_bytes);
    bool res = check_persisted_parts(root_path, expected_buffer, total_size, persist, ranges);

    cout << "on-disk contents " << (res ? "match expected persisted parts"
                                       : "DO NOT match expected persisted parts")
         << endl;

    delete[] expected_buffer;

    // Clean up backing file.
    unlink(root_path.c_str());

    return res ? 0 : 1;
}
