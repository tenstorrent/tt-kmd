// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Tests for asynchronous SMC messaging: TENSTORRENT_IOCTL_SMC_SUBMIT, with
// completions read() from the fd.  They need firmware with an SMC message
// mailbox and the test opcodes, and skip without one.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "ioctl.h"
#include "../smc_msg_proto.h"

#include "enumeration.h"
#include "devfd.h"
#include "test_failure.h"
#include "util.h"

std::string ResetDevice(const EnumeratedDevice &dev, int fd);

namespace
{

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr unsigned FD_CREDITS = 16;	// SMCMSG_FD_CREDITS in smcmsg.c

struct Request
{
    tenstorrent_smc_submit s{};

    Request(uint16_t opcode, uint64_t cookie)
    {
        s.argsz = sizeof(s);
        s.opcode = opcode;
        s.cookie = cookie;
    }

    template <class T> Request &args(const T &a)
    {
        static_assert(sizeof(T) <= TENSTORRENT_SMC_ARGS_MAX);
        memcpy(s.args, &a, sizeof(a));
        s.arg_len = sizeof(a);
        return *this;
    }

    Request &bulk(uint8_t dir, uint32_t index, uint64_t offset, uint32_t len)
    {
        s.bulk_dir = dir;
        s.bulk_buf_index = index;
        s.bulk_offset = offset;
        s.bulk_len = len;
        return *this;
    }
};

// Returns 0 or -errno.
int submit(int fd, Request &r)
{
    if (ioctl(fd, TENSTORRENT_IOCTL_SMC_SUBMIT, &r.s) != 0)
        return -errno;
    return 0;
}

void must_submit(int fd, Request &r)
{
    int e = submit(fd, r);
    if (e != 0)
        THROW_TEST_FAILURE("SMC_SUBMIT of opcode " + std::to_string(r.s.opcode) + " failed: " +
                           std::to_string(e));
}

bool wait_readable(int fd, int timeout_ms)
{
    pollfd p{ fd, POLLIN, 0 };
    return poll(&p, 1, timeout_ms) == 1 && (p.revents & POLLIN);
}

tenstorrent_smc_completion read_one(int fd, int timeout_ms = 5000)
{
    tenstorrent_smc_completion c{};

    if (!wait_readable(fd, timeout_ms))
        THROW_TEST_FAILURE("No SMC completion within " + std::to_string(timeout_ms) + " ms");

    ssize_t n = read(fd, &c, sizeof(c));
    if (n != sizeof(c))
        THROW_TEST_FAILURE("read() of a completion returned " + std::to_string(n) + ", errno " +
                           std::to_string(errno));
    return c;
}

template <class T> T rsp_as(const tenstorrent_smc_completion &c)
{
    T t{};
    if (c.rsp_len < sizeof(T))
        THROW_TEST_FAILURE("Response too short: " + std::to_string(c.rsp_len));
    memcpy(&t, c.rsp, sizeof(t));
    return t;
}

void expect_ok(const tenstorrent_smc_completion &c, uint64_t cookie)
{
    if (c.cookie != cookie)
        THROW_TEST_FAILURE("Expected cookie " + std::to_string(cookie) + ", got " + std::to_string(c.cookie));
    if (c.error != 0)
        THROW_TEST_FAILURE("Completion " + std::to_string(cookie) + " failed: " + std::to_string(c.error));
    if (c.status != SMC_MSG_STATUS_OK)
        THROW_TEST_FAILURE("Completion " + std::to_string(cookie) + " has status " + std::to_string(c.status));
}

uint32_t ping(int fd, uint32_t value, uint64_t cookie)
{
    Request r(SMC_MSG_OP_PING, cookie);
    r.args(smc_msg_PING_args{ value });
    must_submit(fd, r);

    auto c = read_one(fd);
    expect_ok(c, cookie);
    auto rsp = rsp_as<smc_msg_PING_rsp>(c);
    if (rsp.value != value + 1)
        THROW_TEST_FAILURE("PING returned " + std::to_string(rsp.value));
    return rsp.fw_epoch;
}

std::string debugfs_dir(const EnumeratedDevice &dev)
{
    return "/sys/kernel/debug/tenstorrent/" + dev.path.substr(dev.path.find_last_of('/') + 1) + "/";
}

// Parse the smcmsg debugfs file, if we may read it.
std::map<std::string, std::string> stats(const EnumeratedDevice &dev)
{
    std::map<std::string, std::string> m;
    std::ifstream f(debugfs_dir(dev) + "smcmsg");
    std::string line;

    while (std::getline(f, line)) {
        auto colon = line.find(':');
        if (colon != std::string::npos)
            m[line.substr(0, colon)] = line.substr(colon + 2);
    }
    return m;
}

uint64_t stat(const EnumeratedDevice &dev, const std::string &key)
{
    auto m = stats(dev);
    if (!m.count(key))
        THROW_TEST_FAILURE("No " + key + " in smcmsg debugfs");
    return std::stoull(m[key], nullptr, 0);
}

uint32_t crc32_ieee(const uint8_t *p, size_t n)
{
    uint32_t crc = ~0u;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1));
    }
    return ~crc;
}

struct DmaBuf
{
    void *ptr = MAP_FAILED;
    size_t size = 0;

    DmaBuf(int fd, uint32_t size, uint8_t index)
    {
        tenstorrent_allocate_dma_buf a{};
        a.in.requested_size = size;
        a.in.buf_index = index;
        if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF, &a) != 0)
            THROW_TEST_FAILURE("ALLOCATE_DMA_BUF failed: " + std::to_string(errno));
        this->size = a.out.size;
        ptr = mmap(nullptr, this->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, a.out.mapping_offset);
        if (ptr == MAP_FAILED)
            THROW_TEST_FAILURE("mmap of DMA buffer failed");
    }

    ~DmaBuf()
    {
        if (ptr != MAP_FAILED)
            munmap(ptr, size);
    }

    uint32_t *words() { return static_cast<uint32_t *>(ptr); }
};

void VerifyBasics(int fd)
{
    uint32_t epoch = ping(fd, 41, 1);
    if (epoch == 0)
        THROW_TEST_FAILURE("PING reported firmware epoch 0");

    Request r(SMC_MSG_OP_GET_INFO, 2);
    must_submit(fd, r);
    auto c = read_one(fd);
    expect_ok(c, 2);
    if (c.opcode != SMC_MSG_OP_GET_INFO)
        THROW_TEST_FAILURE("Completion has the wrong opcode");
    auto info = rsp_as<smc_msg_GET_INFO_rsp>(c);
    if ((info.proto_version >> 16) != SMC_MSG_PROTO_VERSION_MAJOR || info.num_slots == 0 ||
        info.fw_epoch != epoch || info.chiplets_ready != 1 || info.max_bulk == 0)
        THROW_TEST_FAILURE("GET_INFO response is wrong");
    std::cout << "  SMC messaging: protocol " << (info.proto_version >> 16) << '.'
              << (info.proto_version & 0xFFFF) << ", " << info.num_slots << " slots, max bulk "
              << info.max_bulk << ", firmware " << std::hex << info.fw_version << ", epoch "
              << info.fw_epoch << std::dec << ", up " << info.uptime_ms << " ms, PING took "
              << c.fw_elapsed_us << " us in firmware\n";

    // A telemetry tag every firmware has: the bundle version (tag 28 in
    // telemetry.h), which GET_INFO also reports.
    Request t(SMC_MSG_OP_READ_TELEM, 3);
    t.args(smc_msg_READ_TELEM_args{ 28, 0 });
    must_submit(fd, t);
    c = read_one(fd);
    expect_ok(c, 3);
    if (rsp_as<smc_msg_READ_TELEM_rsp>(c).value != info.fw_version)
        THROW_TEST_FAILURE("READ_TELEM of the bundle version disagrees with GET_INFO");

    Request bad(SMC_MSG_OP_READ_TELEM, 4);
    bad.args(smc_msg_READ_TELEM_args{ 0xFFFF, 0 });
    must_submit(fd, bad);
    c = read_one(fd);
    if (c.error != 0 || c.status != SMC_MSG_READ_TELEM_STATUS_NO_TAG)
        THROW_TEST_FAILURE("READ_TELEM of a missing tag: status " + std::to_string(c.status));

    // Firmware validates arguments: a short PING is BAD_ARGS.
    Request shortp(SMC_MSG_OP_PING, 5);
    shortp.s.arg_len = 2;
    must_submit(fd, shortp);
    c = read_one(fd);
    if (c.error != 0 || c.status != SMC_MSG_STATUS_BAD_ARGS)
        THROW_TEST_FAILURE("Short PING: status " + std::to_string(c.status));

    // Target chiplet 1 doesn't exist on Blackhole.
    Request tgt(SMC_MSG_OP_PING, 6);
    tgt.args(smc_msg_PING_args{ 1 });
    tgt.s.target = 1;
    must_submit(fd, tgt);
    c = read_one(fd);
    if (c.error != 0 || c.status != SMC_MSG_STATUS_BAD_TARGET)
        THROW_TEST_FAILURE("PING to chiplet 1: status " + std::to_string(c.status));

    // NO_MSI: the driver's scan finds it anyway.
    Request nomsi(SMC_MSG_OP_PING, 7);
    nomsi.args(smc_msg_PING_args{ 9 });
    nomsi.s.flags = TENSTORRENT_SMC_SUBMIT_NO_MSI;
    must_submit(fd, nomsi);
    c = read_one(fd);
    expect_ok(c, 7);
}

void VerifyValidation(int fd)
{
    auto expect = [&](Request &r, int err, const char *what) {
        int e = submit(fd, r);
        if (e != -err)
            THROW_TEST_FAILURE(std::string(what) + ": expected " + std::to_string(-err) + ", got " +
                               std::to_string(e));
    };

    Request r(0x7777, 0);
    expect(r, EOPNOTSUPP, "Unknown opcode");

    Request ko(SMC_MSG_OP_TELEM_START, 0);
    ko.args(smc_msg_TELEM_START_args{});
    expect(ko, EPERM, "Kernel-only opcode");

    Request flags(SMC_MSG_OP_PING, 0);
    flags.s.flags = 0x80;
    expect(flags, EINVAL, "Unknown flag");

    Request big(SMC_MSG_OP_PING, 0);
    big.s.arg_len = TENSTORRENT_SMC_ARGS_MAX + 1;
    expect(big, EINVAL, "arg_len too large");

    Request rsv(SMC_MSG_OP_PING, 0);
    rsv.s.reserved0 = 1;
    expect(rsv, EINVAL, "Reserved field set");

    Request small(SMC_MSG_OP_PING, 0);
    small.s.argsz = sizeof(small.s) - 1;
    expect(small, EINVAL, "argsz too small");

    Request bulk(SMC_MSG_OP_PING, 0);
    bulk.bulk(TENSTORRENT_SMC_BULK_IN, 0, 0, 4096);
    expect(bulk, EINVAL, "Bulk buffer on an opcode without bulk data");

    Request nobulk(SMC_MSG_OP_TEST_BULK_FILL, 0);
    expect(nobulk, EINVAL, "Bulk opcode without a buffer");

    Request nobuf(SMC_MSG_OP_TEST_BULK_FILL, 0);
    nobuf.bulk(TENSTORRENT_SMC_BULK_IN, 7, 0, 4096);
    expect(nobuf, EINVAL, "Bulk buffer that doesn't exist");

    Request dir(SMC_MSG_OP_TEST_BULK_FILL, 0);
    dir.bulk(TENSTORRENT_SMC_BULK_OUT, 0, 0, 4096);
    expect(dir, EINVAL, "Bulk in the wrong direction");

    Request admin(SMC_MSG_OP_TEST_ADMIN, 8);
    if (geteuid() == 0) {
        must_submit(fd, admin);
        expect_ok(read_one(fd), 8);
    } else {
        expect(admin, EPERM, "CAP_SYS_ADMIN opcode");
    }

    // Nothing pending: a non-blocking read fails, and poll() has no POLLIN.
    int flags_before = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, flags_before | O_NONBLOCK);
    tenstorrent_smc_completion c;
    if (read(fd, &c, sizeof(c)) != -1 || errno != EAGAIN)
        THROW_TEST_FAILURE("Non-blocking read with nothing pending did not fail with EAGAIN");
    fcntl(fd, F_SETFL, flags_before);

    if (read(fd, &c, sizeof(c) - 1) != -1 || errno != EINVAL)
        THROW_TEST_FAILURE("Short read did not fail with EINVAL");

    if (wait_readable(fd, 0))
        THROW_TEST_FAILURE("POLLIN with nothing pending");
}

// Every handler runs on a firmware thread.  Deferred messages run in doorbell
// order, bulk messages run on their own thread and can overtake them, and a
// pending handler frees the deferred thread while it waits.
void VerifyOrdering(int fd)
{
    // A ping queues behind a sleep: no handler runs on the dispatcher.
    // Keep the sleep well inside PING's 100 ms deadline, which covers the wait.
    Request sleep(SMC_MSG_OP_TEST_SLEEP, 100);
    sleep.args(smc_msg_TEST_SLEEP_args{ 40 });
    must_submit(fd, sleep);
    Request p(SMC_MSG_OP_PING, 101);
    p.args(smc_msg_PING_args{ 1 });
    must_submit(fd, p);

    auto c1 = read_one(fd);
    auto c2 = read_one(fd);
    expect_ok(c1, 100);
    expect_ok(c2, 101);
    if (c2.fw_elapsed_us < 40000)
        THROW_TEST_FAILURE("PING did not wait for the deferred thread");

    // A bulk message overtakes a sleep.
    DmaBuf buf(fd, 4096, 1);	// VerifyBulk takes index 0 on this fd
    Request slow(SMC_MSG_OP_TEST_SLEEP, 110);
    slow.args(smc_msg_TEST_SLEEP_args{ 300 });
    must_submit(fd, slow);
    Request fill(SMC_MSG_OP_TEST_BULK_FILL, 111);
    fill.args(smc_msg_TEST_BULK_FILL_args{ 7 });
    fill.bulk(TENSTORRENT_SMC_BULK_IN, 1, 0, 4096);
    must_submit(fd, fill);

    c1 = read_one(fd);
    c2 = read_one(fd);
    expect_ok(c1, 111);
    expect_ok(c2, 110);
    uint32_t slept = rsp_as<smc_msg_TEST_SLEEP_rsp>(c2).slept_ms;
    if (slept < 300 || slept > 400 || c2.fw_elapsed_us < 300000)
        THROW_TEST_FAILURE("TEST_SLEEP slept " + std::to_string(slept) + " ms");

    // A pending handler holds no thread: a ping behind it completes first.
    Request pend(SMC_MSG_OP_TEST_PENDING, 120);
    pend.args(smc_msg_TEST_PENDING_args{ 200, 5 });
    must_submit(fd, pend);
    Request p2(SMC_MSG_OP_PING, 121);
    p2.args(smc_msg_PING_args{ 2 });
    must_submit(fd, p2);

    c1 = read_one(fd);
    c2 = read_one(fd);
    expect_ok(c1, 121);
    expect_ok(c2, 120);
    if (rsp_as<smc_msg_TEST_PENDING_rsp>(c2).value != 6)
        THROW_TEST_FAILURE("TEST_PENDING response is wrong");
}

// Deferred messages run in order, and a fd may have FD_CREDITS outstanding.
void VerifyCredits(int fd)
{
    for (unsigned i = 0; i < FD_CREDITS; i++) {
        Request r(SMC_MSG_OP_TEST_SLEEP, 200 + i);
        r.args(smc_msg_TEST_SLEEP_args{ 30 });
        must_submit(fd, r);
    }

    Request extra(SMC_MSG_OP_PING, 999);
    extra.args(smc_msg_PING_args{ 0 });
    if (submit(fd, extra) != -EAGAIN)
        THROW_TEST_FAILURE("Submit beyond the fd's credits did not fail with EAGAIN");

    // Read them in batches, as read() allows.
    std::vector<tenstorrent_smc_completion> got;
    while (got.size() < FD_CREDITS) {
        tenstorrent_smc_completion batch[FD_CREDITS];
        if (!wait_readable(fd, 5000))
            THROW_TEST_FAILURE("Deferred messages did not complete");
        ssize_t n = read(fd, batch, sizeof(batch));
        if (n <= 0 || n % sizeof(batch[0]) != 0)
            THROW_TEST_FAILURE("Batched read returned " + std::to_string(n));
        got.insert(got.end(), batch, batch + n / sizeof(batch[0]));
    }

    for (unsigned i = 0; i < FD_CREDITS; i++)
        expect_ok(got[i], 200 + i);
}

void VerifyBulk(int fd)
{
    DmaBuf buf(fd, 1 << 20, 0);
    uint32_t len = 64 * 1024;
    uint32_t offset = 4096;

    memset(buf.ptr, 0xA5, buf.size);

    Request fill(SMC_MSG_OP_TEST_BULK_FILL, 300);
    fill.args(smc_msg_TEST_BULK_FILL_args{ 0x10000 });
    fill.bulk(TENSTORRENT_SMC_BULK_IN, 0, offset, len);
    must_submit(fd, fill);
    auto c = read_one(fd);
    expect_ok(c, 300);
    if (c.bulk_actual != len)
        THROW_TEST_FAILURE("TEST_BULK_FILL moved " + std::to_string(c.bulk_actual) + " bytes");

    uint32_t *w = buf.words();
    for (uint32_t i = 0; i < len / 4; i++)
        if (w[offset / 4 + i] != 0x10000 + i)
            THROW_TEST_FAILURE("TEST_BULK_FILL data is wrong at word " + std::to_string(i));
    if (w[offset / 4 - 1] != 0xA5A5A5A5 || w[(offset + len) / 4] != 0xA5A5A5A5)
        THROW_TEST_FAILURE("TEST_BULK_FILL wrote outside its range");

    std::cout << "  64 KiB bulk fill took " << c.fw_elapsed_us << " us in firmware\n";

    auto *bytes = static_cast<uint8_t *>(buf.ptr);
    for (uint32_t i = 0; i < len; i++)
        bytes[i] = uint8_t(i * 7 + (i >> 8));

    Request crc(SMC_MSG_OP_TEST_BULK_CRC, 301);
    crc.bulk(TENSTORRENT_SMC_BULK_OUT, 0, 0, len);
    must_submit(fd, crc);
    c = read_one(fd);
    expect_ok(c, 301);
    if (rsp_as<smc_msg_TEST_BULK_CRC_rsp>(c).crc32 != crc32_ieee(bytes, len))
        THROW_TEST_FAILURE("TEST_BULK_CRC disagrees with the host's CRC");

    // Bulk range checks.
    Request unaligned(SMC_MSG_OP_TEST_BULK_CRC, 0);
    unaligned.bulk(TENSTORRENT_SMC_BULK_OUT, 0, 0, 6);
    if (submit(fd, unaligned) != -EINVAL)
        THROW_TEST_FAILURE("Unaligned bulk length accepted");

    Request past(SMC_MSG_OP_TEST_BULK_CRC, 0);
    past.bulk(TENSTORRENT_SMC_BULK_OUT, 0, buf.size - 4096, 8192);
    if (submit(fd, past) != -EINVAL)
        THROW_TEST_FAILURE("Bulk range past the buffer accepted");

    Request huge(SMC_MSG_OP_TEST_BULK_CRC, 0);
    huge.bulk(TENSTORRENT_SMC_BULK_OUT, 0, 0, 0);
    if (submit(fd, huge) != -EINVAL)
        THROW_TEST_FAILURE("Zero-length bulk accepted");
}

// A message that misses its deadline completes with -ETIMEDOUT; firmware's
// late completion is absorbed, and the slot comes back.
void VerifyTimeout(const EnumeratedDevice &dev, int fd)
{
    bool can_stat = !stats(dev).empty();
    uint64_t late = can_stat ? stat(dev, "late") : 0;

    Request r(SMC_MSG_OP_TEST_SLEEP, 400);	// TEST_SLEEP's deadline is 1000 ms
    r.args(smc_msg_TEST_SLEEP_args{ 1500 });
    auto start = Clock::now();
    must_submit(fd, r);

    auto c = read_one(fd, 3000);
    auto took = std::chrono::duration_cast<milliseconds>(Clock::now() - start).count();
    if (c.cookie != 400 || c.error != -ETIMEDOUT)
        THROW_TEST_FAILURE("Overdue message completed with " + std::to_string(c.error));
    if (took < 1000 || took > 1300)
        THROW_TEST_FAILURE("Overdue message timed out after " + std::to_string(took) + " ms");

    // Firmware is still sleeping; its completion arrives late and is absorbed.
    std::this_thread::sleep_for(milliseconds(700));
    ping(fd, 3, 401);

    if (can_stat && stat(dev, "late") != late + 1)
        THROW_TEST_FAILURE("Late completion was not absorbed");
    if (wait_readable(fd, 0))
        THROW_TEST_FAILURE("Late completion was delivered");
}

// Closing a fd with messages in flight, one of them moving data into the
// fd's buffer.  The buffer must outlive the fd until firmware is done.
void VerifyCloseInFlight(const EnumeratedDevice &dev, int fd)
{
    for (int round = 0; round < 3; round++) {
        DevFd other(dev.path);
        int ofd = other.get();
        tenstorrent_allocate_dma_buf a{};
        a.in.requested_size = 1 << 20;
        a.in.buf_index = 0;
        if (ioctl(ofd, TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF, &a) != 0)
            THROW_TEST_FAILURE("ALLOCATE_DMA_BUF failed");

        Request fill(SMC_MSG_OP_TEST_BULK_FILL, 500);
        fill.args(smc_msg_TEST_BULK_FILL_args{ 1 });
        fill.bulk(TENSTORRENT_SMC_BULK_IN, 0, 0, 1 << 20);
        must_submit(ofd, fill);

        Request sleep(SMC_MSG_OP_TEST_SLEEP, 501);
        sleep.args(smc_msg_TEST_SLEEP_args{ 100 });
        must_submit(ofd, sleep);
    }	// closed with both in flight

    std::this_thread::sleep_for(milliseconds(2000));
    ping(fd, 4, 502);

    if (!stats(dev).empty() && stat(dev, "inflight") != 0)
        THROW_TEST_FAILURE("Messages of a closed fd are still in flight");
}

void VerifyMany(const EnumeratedDevice &dev, int fd)
{
    // One fd, pipelined.
    const unsigned N = 2000;
    unsigned sent = 0, done = 0;
    auto start = Clock::now();

    while (done < N) {
        while (sent < N && sent - done < FD_CREDITS) {
            Request r(SMC_MSG_OP_PING, sent);
            r.args(smc_msg_PING_args{ sent * 3 });
            must_submit(fd, r);
            sent++;
        }

        auto c = read_one(fd);
        if (c.error || c.status || rsp_as<smc_msg_PING_rsp>(c).value != c.cookie * 3 + 1)
            THROW_TEST_FAILURE("Pipelined PING " + std::to_string(c.cookie) + " is wrong");
        done++;
    }

    auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    std::cout << "  " << N << " pipelined PINGs: " << us / N << " us each\n";

    // Several fds at once.
    std::atomic<bool> failed{ false };
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&, t] {
            try {
                DevFd own(dev.path);
                for (unsigned i = 0; i < 300; i++) {
                    if (i % 50 == 0) {
                        Request p(SMC_MSG_OP_TEST_PENDING, 1u << 20 | i);
                        p.args(smc_msg_TEST_PENDING_args{ 5, i });
                        must_submit(own.get(), p);
                        auto c = read_one(own.get());
                        // Firmware has 8 pending timers: BUSY is an answer too.
                        if (c.error || (c.status != SMC_MSG_STATUS_OK && c.status != SMC_MSG_STATUS_BUSY))
                            THROW_TEST_FAILURE("TEST_PENDING from a thread failed");
                    }
                    ping(own.get(), t * 1000 + i, i);
                }
            } catch (...) {
                failed = true;
            }
        });
    }
    for (auto &t : threads)
        t.join();
    if (failed)
        THROW_TEST_FAILURE("Concurrent fds failed");
}

// Bad doorbells are dropped and counted by firmware, and break nothing.
void VerifyInjection(const EnumeratedDevice &dev, int fd)
{
    std::string inject = debugfs_dir(dev) + "smcmsg_inject";

    if (access(inject.c_str(), W_OK) != 0) {
        std::cout << "  Skipping doorbell injection: no access to " << inject << '\n';
        return;
    }

    auto write_cmd = [&](const char *cmd) {
        std::ofstream f(inject);
        f << cmd;
        f.close();
        if (!f)
            THROW_TEST_FAILURE(std::string("Writing ") + cmd + " to smcmsg_inject failed");
    };

    uint64_t bad_tag = stat(dev, "fw_err_bad_tag");
    uint64_t bad_slot = stat(dev, "fw_err_bad_slot");
    uint64_t bad_db = stat(dev, "fw_err_bad_doorbell");

    write_cmd("bad_tag");
    write_cmd("bad_slot");
    write_cmd("bad_doorbell");
    write_cmd("ping");
    ping(fd, 5, 600);

    if (stat(dev, "fw_err_bad_tag") != bad_tag + 1 || stat(dev, "fw_err_bad_slot") != bad_slot + 1 ||
        stat(dev, "fw_err_bad_doorbell") != bad_db + 1)
        THROW_TEST_FAILURE("Firmware did not count the bad doorbells");
}

bool have_mailbox(int fd)
{
    Request r(SMC_MSG_OP_PING, 0);
    r.args(smc_msg_PING_args{ 0 });
    int e = submit(fd, r);
    if (e == -ENODEV)
        return false;
    if (e != 0)
        THROW_TEST_FAILURE("First SMC_SUBMIT failed: " + std::to_string(e));
    expect_ok(read_one(fd), 0);
    return true;
}

void VerifyReset(const EnumeratedDevice &dev)
{
    DevFd old_fd(dev.path);
    uint32_t epoch = ping(old_fd.get(), 1, 1);

    // In flight across the reset: it completes with -EIO.
    Request r(SMC_MSG_OP_TEST_SLEEP, 2);
    r.args(smc_msg_TEST_SLEEP_args{ 500 });
    must_submit(old_fd.get(), r);

    std::string path;
    {
        DevFd resetter(dev.path);
        path = ResetDevice(dev, resetter.get());
    }

    tenstorrent_smc_completion c{};
    if (read(old_fd.get(), &c, sizeof(c)) != sizeof(c) || c.cookie != 2 || c.error != -EIO)
        THROW_TEST_FAILURE("Message in flight at reset did not fail with -EIO");

    // The fd is stale now.
    if (submit(old_fd.get(), r) != -ENODEV)
        THROW_TEST_FAILURE("SMC_SUBMIT on a pre-reset fd did not fail with ENODEV");
    if (read(old_fd.get(), &c, sizeof(c)) != -1 || errno != ENODEV)
        THROW_TEST_FAILURE("read() on a pre-reset fd did not fail with ENODEV");

    DevFd fd(path);
    if (ping(fd.get(), 2, 3) == epoch)
        THROW_TEST_FAILURE("Firmware epoch did not change across a reset");
}

} // namespace

void TestSmcSubmit(const EnumeratedDevice &dev)
{
    DevFd dev_fd(dev.path);
    int fd = dev_fd.get();

    if (!have_mailbox(fd)) {
        std::cout << "Skipping SMC submit tests: firmware has no SMC message mailbox\n";
        return;
    }

    VerifyBasics(fd);
    VerifyValidation(fd);
    VerifyOrdering(fd);
    VerifyCredits(fd);
    VerifyBulk(fd);
    VerifyTimeout(dev, fd);
    VerifyCloseInFlight(dev, fd);
    VerifyMany(dev, fd);
    VerifyInjection(dev, fd);
}

void TestSmcSubmitReset(const EnumeratedDevice &dev)
{
    {
        DevFd fd(dev.path);
        if (!have_mailbox(fd.get())) {
            std::cout << "Skipping SMC submit reset test: firmware has no SMC message mailbox\n";
            return;
        }
    }

    VerifyReset(dev);
}
