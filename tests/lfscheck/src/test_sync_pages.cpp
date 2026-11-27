/*
 * Simple single-threaded test to exercise lazyfs "sync-pages" faults.
 *
 * The test will create the file under the mount point, write multiple pages
 * of data without fsync, then send a sync-pages command through the FIFO
 * to instruct LazyFS to flush pages for the file.
 *
 * The on-disk result is verified by reading the backing root directory
 * directly, because the FUSE mount may still serve the full cached content.
 */

#include <algorithm>
#include <argparse/argparse.hpp>
#include <cmath>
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
#include <unordered_set>
#include <vector>

#include "lfscheck/utils.hpp"

using namespace std;

const size_t PAGE_SIZE = 4096;

enum class Pages {
    ALL,            // Sync all pages
    FIRST_HALF,     // Sync first half of the pages
    SECOND_HALF,    // Sync second half of the pages
    FIRST,          // Sync first page
    LAST,           // Sync last page
    FIRST_AND_LAST, // Sync first and last pages
    INTERLEAVED,    // Sync interleaved pages
    NUMBERED,       // Sync explicitly listed pages
    RANDOM          // Sync random pages
};

// ---------------------------------------

bool is_numbered_pages(const string& option) {
    return option.find(',') != string::npos ||
           (option.length() > 0 && isdigit(option[0]));
}

Pages parse_pages_option(const string& option) {
    if (is_numbered_pages(option)) return Pages::NUMBERED;
    if (option == "all") return Pages::ALL;
    if (option == "first-half") return Pages::FIRST_HALF;
    if (option == "second-half") return Pages::SECOND_HALF;
    if (option == "first") return Pages::FIRST;
    if (option == "last") return Pages::LAST;
    if (option == "first-and-last") return Pages::FIRST_AND_LAST;
    if (option == "interleaved") return Pages::INTERLEAVED;
    if (option == "random") return Pages::RANDOM;

    throw invalid_argument("Invalid pages option: " + option);
}

vector<int> parse_numbered_pages(const string& option) {
    vector<int> pages;
    size_t start = 0;
    size_t end = option.find(',');

    while (end != string::npos) {
        pages.push_back(stoi(option.substr(start, end - start)));
        start = end + 1;
        end = option.find(',', start);
    }
    pages.push_back(stoi(option.substr(start)));

    return pages;
}

unordered_set<int> compute_synced_set(Pages fault,
                                      const vector<int>& numbered_pages,
                                      int num_pages) {
    unordered_set<int> synced;

    switch (fault) {
        case Pages::ALL:
            for (int i = 0; i < num_pages; i++) synced.insert(i);
            break;
        case Pages::FIRST_HALF:
            for (int i = 0; i < num_pages / 2; i++) synced.insert(i);
            break;
        case Pages::SECOND_HALF:
            for (int i = num_pages / 2; i < num_pages; i++) synced.insert(i);
            break;
        case Pages::FIRST:
            if (num_pages > 0) synced.insert(0);
            break;
        case Pages::LAST:
            if (num_pages > 0) synced.insert(num_pages - 1);
            break;
        case Pages::FIRST_AND_LAST:
            if (num_pages > 0) {
                synced.insert(0);
                synced.insert(num_pages - 1);
            }
            break;
        case Pages::INTERLEAVED:
            for (int i = 0; i < num_pages; i += 2) synced.insert(i);
            break;
        case Pages::NUMBERED:
            for (int p : numbered_pages) {
                if (p >= 0 && p < num_pages) synced.insert(p);
            }
            break;
        case Pages::RANDOM:
            srand(time(nullptr));
            for (int i = 0; i < num_pages; i++) {
                if (rand() % 2 == 0) synced.insert(i);
            }
            break;
    }

    return synced;
}

bool compare_buffers(const char* expected,
                     const char* real,
                     size_t total_size,
                     Pages fault,
                     const vector<int>& numbered_pages) {
    int num_pages = (int)ceil((double)total_size / PAGE_SIZE);
    unordered_set<int> synced = compute_synced_set(fault, numbered_pages, num_pages);

    for (int page = 0; page < num_pages; page++) {
        size_t offset = (size_t)page * PAGE_SIZE;
        size_t len = min(PAGE_SIZE, total_size - offset);

        if (synced.count(page)) {
            if (memcmp(expected + offset, real + offset, len) != 0) {
                cerr << "page " << page << " should be synced but differs" << endl;
                return false;
            }
        }
    }

    return true;
}

bool check_file_contents(const string& path,
                         const char* expected_buffer,
                         size_t total_size,
                         Pages fault,
                         const vector<int>& numbered_pages) {
    char* read_buffer = new char[total_size];
    bool ok = lfscheck::read_file(path, read_buffer, total_size);
    if (!ok) {
        delete[] read_buffer;
        return false;
    }

    bool res = compare_buffers(expected_buffer, read_buffer, total_size, fault, numbered_pages);
    delete[] read_buffer;
    return res;
}

// ---------------------------------------

int main(int argc, char** argv) {
    argparse::ArgumentParser ap("test_sync_pages");

    ap.add_argument("-f", "--fifo").required().help("lazyfs FIFO path");
    ap.add_argument("-m", "--mount").required().help("lazyfs mount point");
    ap.add_argument("-r", "--root").required().help("lazyfs backing root directory");
    ap.add_argument("-p", "--path").required().help("relative path of test file to create");
    ap.add_argument("-z", "--size").required().help("total size of test file in bytes").scan<'i', int>();
    ap.add_argument("-fi", "--fault-injection")
        .required()
        .help("type of fault to inject for sync-pages: a part type (all, first-half, second-half, "
              "first, last, first-and-last, interleaved, random) or a comma-separated list of page "
              "numbers. Note: numbered pages are validated as positive integers (e.g., 1,3).");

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
    string fault_injection = ap.get<string>("--fault-injection");

    Pages pages_option;
    vector<int> numbered_pages;
    try {
        pages_option = parse_pages_option(fault_injection);
    } catch (const invalid_argument& e) {
        cerr << e.what() << endl;
        return 1;
    }

    if (pages_option == Pages::NUMBERED) {
        numbered_pages = parse_numbered_pages(fault_injection);
    }

    if (fifo.empty() || mount.empty() || root.empty() || rel_path.empty() || total_size == 0) {
        cerr << "Missing required arguments or invalid size.\n";
        cerr << "Usage: " << argv[0]
             << " -f <fifo> -m <mount> -r <root> -p <path> -z <size> -fi <fault-injection>\n";
        return 1;
    }

    string mount_path = filesystem::absolute(mount + "/" + rel_path).string();
    string root_path = filesystem::absolute(root + "/" + rel_path).string();

    filesystem::create_directories(filesystem::path(root_path).parent_path());

    cout << "creating test file: " << mount_path << " (" << total_size << " bytes)" << endl;

    int fd = open(mount_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (fd < 0) {
        perror("open create: could not create test file");
        return 1;
    }

    char* expected_buffer = new char[total_size];
    int written = lfscheck::write_pattern(fd, expected_buffer, total_size, PAGE_SIZE);
    if (written < 0 || (size_t)written != total_size) {
        cerr << "error writing test file" << endl;
        close(fd);
        delete[] expected_buffer;
        return 1;
    }

    // LazyFS commands refer to files by their backing root path.
    string command = "lazyfs::sync-pages::timing=now::pages=" + fault_injection +
                     "::file=" + root_path + "::sync-other-files=true";

    cout << "sending command to FIFO " << fifo << ": " << command << endl;

    if (!lfscheck::send_fifo_command(fifo, command)) {
        cerr << "failed to send sync-pages command" << endl;
        close(fd);
        delete[] expected_buffer;
        return 1;
    }

    cout << "command sent, waiting 3s for LazyFS to process..." << endl;
    std::this_thread::sleep_for(std::chrono::seconds(3));

    close(fd);

    bool res = check_file_contents(root_path, expected_buffer, total_size, pages_option, numbered_pages);

    cout << "on-disk contents "
         << (res ? "match expected data after sync-pages" : "DO NOT match expected data after sync-pages")
         << endl;

    delete[] expected_buffer;

    // Clean up backing file.
    unlink(root_path.c_str());

    return res ? 0 : 1;
}
