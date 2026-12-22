/* SPDX-License-Identifier: Apache-2.0 */
#ifndef TEST_READING_FONT_VALIDATE_DFS_POSIX_H
#define TEST_READING_FONT_VALIDATE_DFS_POSIX_H

#include <fcntl.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#include <stdio.h>
typedef long long test_off_t;
#define off_t test_off_t
int test_open(const char *path, int flags, int mode);
int test_read(int fd, void *buf, unsigned int n);
test_off_t test_lseek(int fd, test_off_t offset, int whence);
int test_close(int fd);
int test_fstat(int fd, struct _stat64 *st);
#define open test_open
#define read test_read
#define lseek test_lseek
#define close test_close
#define stat _stat64
#define fstat test_fstat
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#else
#include <unistd.h>
#endif

#endif
