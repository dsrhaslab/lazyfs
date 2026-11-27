/*
 * Shared helpers for LazyFS lfscheck tests.
 */

#ifndef LFSCHECK_UTILS_HPP
#define LFSCHECK_UTILS_HPP

#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>

namespace lfscheck {

/**
 * @brief Write a command to the LazyFS FIFO.
 *
 * @param fifo_path Path to the LazyFS faults FIFO.
 * @param command Command string to send (newline will be appended).
 * @return true on success, false on failure.
 */
inline bool send_fifo_command(const std::string& fifo_path, const std::string& command) {
    int fd_fifo = open(fifo_path.c_str(), O_WRONLY);
    if (fd_fifo < 0) {
        perror("open fifo");
        return false;
    }

    std::string cmd = command + "\n";
    ssize_t rc = write(fd_fifo, cmd.c_str(), cmd.size());
    if (rc < 0) {
        perror("write fifo");
        close(fd_fifo);
        return false;
    }

    close(fd_fifo);
    return true;
}

/**
 * @brief Write a sequence of distinct characters to a file descriptor, one page at a time.
 *        The buffer is filled with the same data written to the file.
 *
 * @param fd File descriptor to write to.
 * @param buffer Buffer to fill with the written data (must be at least total_size bytes).
 * @param total_size Total number of bytes to write.
 * @param page_size Page size used to cycle characters.
 * @return Number of bytes written, or -1 on error.
 */
inline int write_pattern(int fd, char* buffer, size_t total_size, size_t page_size = 4096) {
    size_t written = 0;
    char current_char = 'A';

    while (written < total_size) {
        size_t to_write = std::min(page_size, total_size - written);
        char page_buf[page_size];
        memset(page_buf, current_char, to_write);

        ssize_t w = write(fd, page_buf, to_write);
        if (w < 0) {
            perror("write");
            return -1;
        }

        memset(buffer + written, current_char, to_write);

        current_char++;
        if (current_char > 'Z') {
            current_char = 'A';
        }
        written += (size_t)w;
    }

    return (int)written;
}

/**
 * @brief Read the contents of a file into a buffer.
 *
 * @param path Path to the file.
 * @param buffer Buffer to read into (must be at least size bytes).
 * @param size Number of bytes to read.
 * @return true on success, false on failure.
 */
inline bool read_file(const std::string& path, char* buffer, size_t size) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        perror("open for read");
        return false;
    }

    ssize_t r = read(fd, buffer, size);
    if (r < 0) {
        perror("read");
        close(fd);
        return false;
    }

    close(fd);
    return true;
}

/**
 * @brief Compare two buffers and print a message if they differ.
 *
 * @param expected Expected buffer.
 * @param actual Actual buffer.
 * @param size Number of bytes to compare.
 * @param msg Message prefix printed on mismatch.
 * @return true if buffers match, false otherwise.
 */
inline bool expect_equal(const char* expected,
                         const char* actual,
                         size_t size,
                         const std::string& msg) {
    if (memcmp(expected, actual, size) == 0) {
        return true;
    }

    std::cerr << msg << ": buffers differ" << std::endl;
    return false;
}

} // namespace lfscheck

#endif // LFSCHECK_UTILS_HPP
