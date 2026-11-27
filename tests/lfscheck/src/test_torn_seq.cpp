/*
 * Single-threaded test to exercise lazyfs "torn-seq" faults.
 *
 * A sequence of writes is performed and only selected operations are persisted.
 * LazyFS is expected to crash after the current system call (return=true), so
 * the test verifies the on-disk state by reading the backing root directory
 * directly.
 */

#include <argparse/argparse.hpp>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <set>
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

bool check_persisted_writes(const string& root_path,
                            int num_writes,
                            size_t write_size,
                            const vector<int>& persist) {
    size_t total_size = (size_t)num_writes * write_size;
    char* read_buffer = new char[total_size];

    // The file may not exist if no write was persisted.
    if (!filesystem::exists(root_path)) {
        if (persist.empty()) {
            delete[] read_buffer;
            return true;
        }
        cerr << "expected file to exist because at least one write should be persisted" << endl;
        delete[] read_buffer;
        return false;
    }

    if (!lfscheck::read_file(root_path, read_buffer, total_size)) {
        delete[] read_buffer;
        return false;
    }

    bool ok = true;
    set<int> persist_set(persist.begin(), persist.end());

    for (int i = 1; i <= num_writes; i++) {
        size_t offset = (size_t)(i - 1) * write_size;
        char expected_char = (char)('A' + ((i - 1) % 26));

        if (persist_set.count(i)) {
            for (size_t j = 0; j < write_size; j++) {
                if (read_buffer[offset + j] != expected_char) {
                    cerr << "write " << i << " should be persisted but byte at offset "
                         << (offset + j) << " differs" << endl;
                    ok = false;
                    break;
                }
            }
        } else {
            for (size_t j = 0; j < write_size; j++) {
                if (read_buffer[offset + j] != 0) {
                    cerr << "write " << i << " should NOT be persisted but byte at offset "
                         << (offset + j) << " is non-zero" << endl;
                    ok = false;
                    break;
                }
            }
        }
    }

    delete[] read_buffer;
    return ok;
}

// ---------------------------------------

int main(int argc, char** argv) {
    argparse::ArgumentParser ap("test_torn_seq");

    ap.add_argument("-f", "--fifo").required().help("lazyfs FIFO path");
    ap.add_argument("-m", "--mount").required().help("lazyfs mount point");
    ap.add_argument("-r", "--root").required().help("lazyfs backing root directory");
    ap.add_argument("-p", "--path").required().help("relative path of test file to create");
    ap.add_argument("-n", "--writes").required().help("number of writes in the sequence").scan<'i', int>();
    ap.add_argument("-z", "--size").required().help("size of each write in bytes").scan<'i', int>();
    ap.add_argument("--persist")
        .required()
        .help("comma-separated list of 1-indexed writes to persist (e.g., 2)");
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
    int num_writes = ap.get<int>("--writes");
    size_t write_size = (size_t)ap.get<int>("--size");
    string persist_str = ap.get<string>("--persist");
    string ret_str = ap.get<string>("--return");

    if (num_writes < 2) {
        cerr << "--writes must be at least 2 for a meaningful torn-seq test" << endl;
        return 1;
    }

    if (ret_str != "true") {
        cerr << "warning: return=false will crash LazyFS before the write syscall returns; "
             << "the test will hang. Use return=true." << endl;
        return 1;
    }

    vector<int> persist = parse_int_list(persist_str);

    string mount_path = filesystem::absolute(mount + "/" + rel_path).string();
    string root_path = filesystem::absolute(root + "/" + rel_path).string();

    filesystem::create_directories(filesystem::path(root_path).parent_path());

    cout << "creating test file: " << mount_path << endl;

    int fd = open(mount_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) {
        perror("open create");
        return 1;
    }

    // Build the torn-seq command. LazyFS matches faults by the backing root path.
    string command = "lazyfs::torn-seq::file=" + root_path + "::op=write::persist=" +
                     persist_str + "::return=" + ret_str;

    cout << "sending command to FIFO " << fifo << ": " << command << endl;

    if (!lfscheck::send_fifo_command(fifo, command)) {
        cerr << "failed to send torn-seq command" << endl;
        close(fd);
        return 1;
    }

    cout << "fault command sent, waiting for LazyFS to register it..." << endl;
    std::this_thread::sleep_for(std::chrono::seconds(1));

    // Perform the sequence of writes, each with a distinct character.
    // The write that triggers the torn-seq fault may fail with ECONNABORTED
    // because LazyFS crashes right after persisting it.
    bool crashed = false;
    for (int i = 0; i < num_writes && !crashed; i++) {
        char ch = (char)('A' + (i % 26));
        char buf[write_size];
        memset(buf, ch, write_size);

        ssize_t w = pwrite(fd, buf, write_size, (off_t)i * (off_t)write_size);
        if (w < 0) {
            cerr << "write " << (i + 1) << " failed (errno=" << errno
                 << "): LazyFS likely crashed during this write" << endl;
            crashed = true;
        } else if ((size_t)w != write_size) {
            cerr << "warning: write " << (i + 1) << " partial (w=" << w << ")" << endl;
        } else {
            cout << "write " << (i + 1) << " completed (" << w << " bytes at offset "
                 << (i * (int)write_size) << ")" << endl;
        }
    }

    if (!crashed) {
        cout << "waiting for LazyFS to process/crash..." << endl;
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }

    close(fd);

    bool res = check_persisted_writes(root_path, num_writes, write_size, persist);

    cout << "on-disk contents " << (res ? "match expected persisted writes"
                                       : "DO NOT match expected persisted writes")
         << endl;

    // Clean up backing file.
    unlink(root_path.c_str());

    return res ? 0 : 1;
}
