// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
// SPDX-License-Identifier: GPL-2.0-only

// Tests for TENSTORRENT_URING_CMD_WAIT_COUNTER. The host plays the device: it
// advances the counter through the DMA buffer's mapping, then has ARC raise an
// MSI (firmware message SEND_PCIE_MSI, Blackhole only). They need liburing 2.2
// or newer at build time, and are skipped without it or when the device
// answers EOPNOTSUPP (no interrupt, or a kernel older than 6.6).
//
// Verify that a wait completes at once when its counter has already reached
// the target, also across wrap-around.
// Verify that a wait completes on the MSI that follows the counter, also
// across wrap-around, and that of several waits one MSI completes exactly
// those whose targets were reached.
// Verify that a wait whose counter moved without an MSI completes with 0 at
// its timeout, and that one whose counter didn't move fails with ETIMEDOUT.
// Verify that a wait fails with EINVAL for non-zero flags or reserved bytes, a
// buffer the fd doesn't have, a misaligned offset or one past the buffer, a
// timeout of 0 or over the limit, and an unknown command; and with EBUSY past
// the limit of pending waits.
// Verify that closing the fd leaves a pending wait to end by its timeout.

#include <iostream>

#include "enumeration.h"

#ifdef HAVE_LIBURING

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>

#include <liburing.h>

#include <chrono>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>

#include "ioctl.h"

#include "devfd.h"
#include "test_failure.h"
#include "util.h"

namespace
{

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// Blackhole ARC firmware message: raise MSI vector message[1].
constexpr uint32_t ARC_MSG_SEND_PCIE_MSI = 0x17;

constexpr uint8_t BUF_INDEX = 0;
// Where a DRISC done record keeps its count.
constexpr uint32_t COUNTER_OFFSET = 4;
// Long enough never to end a wait the test expects an MSI to end.
constexpr uint32_t LONG_TIMEOUT_MS = 5000;
constexpr uint32_t SHORT_TIMEOUT_MS = 300;
// How long an MSI may take to complete a wait, and how long the test watches
// for a CQE that must not come.
constexpr auto MSI_LATENCY = 1000ms;
constexpr auto QUIET = 100ms;

struct Cqe
{
    uint64_t user_data;
    int res;
};

class Ring
{
public:
    explicit Ring(unsigned int entries = 64)
    {
        int r = io_uring_queue_init(entries, &ring, 0);
        if (r < 0) {
            errno = -r;
            throw_system_error("io_uring_queue_init failed");
        }
    }

    ~Ring() { io_uring_queue_exit(&ring); }

    Ring(const Ring &) = delete;
    Ring &operator=(const Ring &) = delete;

    void submit(int fd, const tenstorrent_wait_counter &args, uint64_t user_data = 0,
                uint32_t cmd_op = TENSTORRENT_URING_CMD_WAIT_COUNTER)
    {
        io_uring_sqe *sqe = io_uring_get_sqe(&ring);
        if (!sqe)
            THROW_TEST_FAILURE("io_uring SQ full");

        // As in dma_write.cpp: cmd_op is the first four bytes of off, and the
        // payload starts at addr3.
        io_uring_prep_rw(IORING_OP_URING_CMD, sqe, fd, nullptr, 0, 0);
        std::memcpy(reinterpret_cast<uint8_t *>(sqe) + offsetof(io_uring_sqe, off), &cmd_op, sizeof(cmd_op));
        static_assert(sizeof(args) == 16, "WAIT_COUNTER payload must fit a 64-byte SQE");
        std::memcpy(reinterpret_cast<uint8_t *>(sqe) + offsetof(io_uring_sqe, addr3), &args, sizeof(args));
        io_uring_sqe_set_data64(sqe, user_data);

        int r = io_uring_submit(&ring);
        if (r != 1) {
            errno = r < 0 ? -r : EIO;
            throw_system_error("io_uring_submit failed");
        }
    }

    // The next CQE, if one comes within timeout.
    std::optional<Cqe> wait(std::chrono::milliseconds timeout)
    {
        __kernel_timespec ts{};
        ts.tv_sec = timeout.count() / 1000;
        ts.tv_nsec = (timeout.count() % 1000) * 1000000;

        io_uring_cqe *cqe;
        int r = io_uring_wait_cqe_timeout(&ring, &cqe, &ts);
        if (r == -ETIME)
            return std::nullopt;
        if (r < 0) {
            errno = -r;
            throw_system_error("io_uring_wait_cqe_timeout failed");
        }

        Cqe c{cqe->user_data, cqe->res};
        io_uring_cqe_seen(&ring, cqe);
        return c;
    }

    // The next CQE's res; fails the test if none comes within timeout.
    int result(std::chrono::milliseconds timeout, const char *what)
    {
        auto c = wait(timeout);
        if (!c)
            THROW_TEST_FAILURE(std::string("WAIT_COUNTER ") + what + ": no CQE");
        return c->res;
    }

    void expect_none(std::chrono::milliseconds timeout, const char *what)
    {
        if (wait(timeout))
            THROW_TEST_FAILURE(std::string("WAIT_COUNTER ") + what + ": unexpected CQE");
    }

private:
    io_uring ring;
};

tenstorrent_wait_counter make_wait(uint32_t target, uint32_t timeout_ms = LONG_TIMEOUT_MS)
{
    tenstorrent_wait_counter w{};
    w.buf_index = BUF_INDEX;
    w.offset = COUNTER_OFFSET;
    w.target = target;
    w.timeout_ms = timeout_ms;
    return w;
}

void expect_result(int got, int want, const char *what)
{
    if (got != want)
        THROW_TEST_FAILURE(std::string("WAIT_COUNTER ") + what + ": got " + std::to_string(got) +
                           ", expected " + std::to_string(want));
}

// A one-page DMA buffer, mapped, with the counter at COUNTER_OFFSET.
class CounterBuffer
{
public:
    explicit CounterBuffer(int fd) : size(page_size())
    {
        tenstorrent_allocate_dma_buf alloc{};
        alloc.in.requested_size = size;
        alloc.in.buf_index = BUF_INDEX;

        if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF, &alloc) != 0)
            throw_system_error("ALLOCATE_DMA_BUF failed");

        mem = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, alloc.out.mapping_offset);
        if (mem == MAP_FAILED)
            throw_system_error("mmap of the DMA buffer failed");
    }

    ~CounterBuffer() { munmap(mem, size); }

    void set(uint32_t value)
    {
        auto *counter = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(mem) + COUNTER_OFFSET);
        __atomic_store_n(counter, value, __ATOMIC_RELEASE);
    }

    uint32_t size;

private:
    void *mem;
};

// Has ARC raise MSI vector 0 and waits for its reply, as a device core
// would raise one after advancing a counter.
void send_msi(int fd)
{
    tenstorrent_smc_msg msg{};
    msg.argsz = sizeof(msg);
    msg.flags = TENSTORRENT_SMC_MSG_POST;
    msg.message[0] = ARC_MSG_SEND_PCIE_MSI;
    msg.message[1] = 0;

    if (ioctl(fd, TENSTORRENT_IOCTL_SMC_MSG, &msg) != 0)
        throw_system_error("SMC_MSG POST of SEND_PCIE_MSI failed");

    auto deadline = Clock::now() + 5s;
    for (;;) {
        msg = {};
        msg.argsz = sizeof(msg);
        msg.flags = TENSTORRENT_SMC_MSG_POLL;

        if (ioctl(fd, TENSTORRENT_IOCTL_SMC_MSG, &msg) == 0)
            break;
        if (errno != EAGAIN)
            throw_system_error("SMC_MSG POLL of SEND_PCIE_MSI failed");
        if (Clock::now() >= deadline)
            THROW_TEST_FAILURE("SEND_PCIE_MSI got no reply");
        std::this_thread::sleep_for(1ms);
    }

    // As UMD reads a Blackhole reply: status in bits 7:0, below 240 when the
    // message ran, and the message's exit code in bits 31:16.
    uint32_t status = msg.message[0] & 0xFF;
    uint32_t exit_code = msg.message[0] >> 16;
    if (status >= 240 || exit_code != 0)
        THROW_TEST_FAILURE("SEND_PCIE_MSI failed: reply word 0x" + std::to_string(msg.message[0]));
}

// Interrupts the device has taken, summed over its MSI vectors in
// /proc/interrupts. Firmware may raise some of its own on vector 0, so a
// change the test didn't cause makes a timing check meaningless, not wrong.
uint64_t interrupt_count(const EnumeratedDevice &dev)
{
    std::set<std::string> irqs;
    for (const auto &e : std::filesystem::directory_iterator(sysfs_dir_for_bdf(dev.location) + "/msi_irqs"))
        irqs.insert(e.path().filename().string());

    std::ifstream proc("/proc/interrupts");
    std::string line;
    uint64_t total = 0;

    while (std::getline(proc, line)) {
        std::istringstream fields(line);
        std::string irq;
        fields >> irq;
        if (irq.empty() || irq.back() != ':' || !irqs.count(irq.substr(0, irq.size() - 1)))
            continue;

        uint64_t n;
        while (fields >> n)
            total += n;
    }

    return total;
}

// A device fd with the counter's buffer, the counter at 0.
struct Setup
{
    explicit Setup(const EnumeratedDevice &dev) : dev_fd(dev.path), buf(dev_fd.get()) {}

    int fd() { return dev_fd.get(); }

    DevFd dev_fd;
    CounterBuffer buf;
    Ring ring;
};

void VerifyAlreadyReached(const EnumeratedDevice &dev)
{
    Setup s(dev);

    s.buf.set(5);
    s.ring.submit(s.fd(), make_wait(5));
    expect_result(s.ring.result(QUIET, "at its target"), 0, "at its target");

    s.ring.submit(s.fd(), make_wait(3));
    expect_result(s.ring.result(QUIET, "past its target"), 0, "past its target");

    s.buf.set(0x10);
    s.ring.submit(s.fd(), make_wait(0xFFFFFFF0));
    expect_result(s.ring.result(QUIET, "past its target across wrap-around"), 0,
                  "past its target across wrap-around");
}

// The counter moves from start to past target, then ARC raises an MSI.
void VerifyWakesOnMsi(const EnumeratedDevice &dev, uint32_t start, uint32_t target, const char *what)
{
    Setup s(dev);

    s.buf.set(start);
    s.ring.submit(s.fd(), make_wait(target));
    s.ring.expect_none(QUIET, what);

    uint64_t before = interrupt_count(dev);
    s.buf.set(target + 1);
    send_msi(s.fd());

    expect_result(s.ring.result(MSI_LATENCY, what), 0, what);
    if (interrupt_count(dev) == before)
        THROW_TEST_FAILURE(std::string("WAIT_COUNTER ") + what + ": the MSI raised no interrupt");
}

void VerifySeveralTargets(const EnumeratedDevice &dev)
{
    Setup s(dev);

    for (uint32_t target = 1; target <= 3; target++)
        s.ring.submit(s.fd(), make_wait(target), target);
    s.ring.expect_none(QUIET, "of three waits");

    s.buf.set(2);
    send_msi(s.fd());

    std::set<uint64_t> done;
    for (int i = 0; i < 2; i++) {
        auto c = s.ring.wait(MSI_LATENCY);
        if (!c)
            THROW_TEST_FAILURE("WAIT_COUNTER of targets 1 and 2: no CQE after the MSI");
        expect_result(c->res, 0, "of targets 1 and 2");
        done.insert(c->user_data);
    }
    if (done != std::set<uint64_t>{1, 2})
        THROW_TEST_FAILURE("WAIT_COUNTER: the MSI for counter 2 completed the wrong waits");

    s.ring.expect_none(QUIET, "of target 3 at counter 2");

    s.buf.set(3);
    send_msi(s.fd());
    auto c = s.ring.wait(MSI_LATENCY);
    if (!c || c->user_data != 3)
        THROW_TEST_FAILURE("WAIT_COUNTER of target 3: no CQE after the second MSI");
    expect_result(c->res, 0, "of target 3");
}

// Without an MSI, only the timeout finds the counter.
void VerifyMovedWithoutMsi(const EnumeratedDevice &dev)
{
    Setup s(dev);
    uint64_t before = interrupt_count(dev);
    auto start = Clock::now();

    s.ring.submit(s.fd(), make_wait(1, SHORT_TIMEOUT_MS));
    s.buf.set(1);

    expect_result(s.ring.result(MSI_LATENCY + std::chrono::milliseconds(SHORT_TIMEOUT_MS), "moved without an MSI"), 0,
                  "moved without an MSI");

    auto elapsed = Clock::now() - start;
    if (interrupt_count(dev) != before)
        std::cout << "WAIT_COUNTER moved without an MSI: an unrelated interrupt came; timing not checked.\n";
    else if (elapsed < std::chrono::milliseconds(SHORT_TIMEOUT_MS))
        THROW_TEST_FAILURE("WAIT_COUNTER moved without an MSI completed before its timeout");
}

void VerifyTimesOut(const EnumeratedDevice &dev)
{
    Setup s(dev);
    auto start = Clock::now();

    s.ring.submit(s.fd(), make_wait(1, SHORT_TIMEOUT_MS));
    expect_result(s.ring.result(MSI_LATENCY + std::chrono::milliseconds(SHORT_TIMEOUT_MS), "never reached"),
                  -ETIMEDOUT, "never reached");

    if (Clock::now() - start < std::chrono::milliseconds(SHORT_TIMEOUT_MS))
        THROW_TEST_FAILURE("WAIT_COUNTER timed out early");
}

void VerifyRejected(const EnumeratedDevice &dev)
{
    Setup s(dev);
    tenstorrent_wait_counter w;

    auto expect_invalid = [&](const tenstorrent_wait_counter &args, const char *what,
                              uint32_t cmd_op = TENSTORRENT_URING_CMD_WAIT_COUNTER) {
        s.ring.submit(s.fd(), args, 0, cmd_op);
        expect_result(s.ring.result(QUIET, what), -EINVAL, what);
    };

    w = make_wait(1);
    w.flags = 1;
    expect_invalid(w, "with non-zero flags");

    w = make_wait(1);
    w.reserved = 1;
    expect_invalid(w, "with a non-zero reserved field");

    w = make_wait(1);
    w.buf_index = BUF_INDEX + 1;
    expect_invalid(w, "on a buffer the fd doesn't have");

    w = make_wait(1);
    w.offset = 2;
    expect_invalid(w, "at a misaligned offset");

    w = make_wait(1);
    w.offset = s.buf.size;
    expect_invalid(w, "past the end of the buffer");

    w = make_wait(1, 0);
    expect_invalid(w, "with a timeout of 0");

    w = make_wait(1, TENSTORRENT_WAIT_COUNTER_MAX_TIMEOUT_MS + 1);
    expect_invalid(w, "with a timeout over the limit");

    expect_invalid(make_wait(0), "with an unknown command", TENSTORRENT_URING_CMD_WAIT_COUNTER + 1);

    // The last word of the buffer is fine.
    w = make_wait(0);
    w.offset = s.buf.size - 4;
    s.ring.submit(s.fd(), w);
    expect_result(s.ring.result(QUIET, "on the last word of the buffer"), 0, "on the last word of the buffer");
}

void VerifyPendingLimit(const EnumeratedDevice &dev)
{
    Setup s(dev);
    Ring ring(2 * TENSTORRENT_WAIT_COUNTER_MAX_PENDING);

    for (unsigned int i = 0; i < TENSTORRENT_WAIT_COUNTER_MAX_PENDING; i++)
        ring.submit(s.fd(), make_wait(1, SHORT_TIMEOUT_MS), i);

    ring.submit(s.fd(), make_wait(1, SHORT_TIMEOUT_MS), TENSTORRENT_WAIT_COUNTER_MAX_PENDING);

    unsigned int timed_out = 0;
    unsigned int busy = 0;
    for (unsigned int i = 0; i <= TENSTORRENT_WAIT_COUNTER_MAX_PENDING; i++) {
        int res = ring.result(MSI_LATENCY + std::chrono::milliseconds(SHORT_TIMEOUT_MS), "at the pending limit");
        timed_out += res == -ETIMEDOUT;
        busy += res == -EBUSY;
    }

    if (timed_out != TENSTORRENT_WAIT_COUNTER_MAX_PENDING || busy != 1)
        THROW_TEST_FAILURE("WAIT_COUNTER at the pending limit: expected " +
                           std::to_string(TENSTORRENT_WAIT_COUNTER_MAX_PENDING) + " ETIMEDOUT and 1 EBUSY, got " +
                           std::to_string(timed_out) + " and " + std::to_string(busy));
}

void VerifyCloseWhileWaiting(const EnumeratedDevice &dev)
{
    Ring ring;

    int fd = open(dev.path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0)
        throw_system_error("open " + dev.path + " failed");

    // The buffer goes with the fd.
    {
        tenstorrent_allocate_dma_buf alloc{};
        alloc.in.requested_size = page_size();
        alloc.in.buf_index = BUF_INDEX;
        if (ioctl(fd, TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF, &alloc) != 0) {
            close(fd);
            throw_system_error("ALLOCATE_DMA_BUF failed");
        }
    }

    ring.submit(fd, make_wait(1, SHORT_TIMEOUT_MS));
    close(fd);

    expect_result(ring.result(MSI_LATENCY + std::chrono::milliseconds(SHORT_TIMEOUT_MS), "after close()"),
                  -ETIMEDOUT, "after close()");
}

// Whether io_uring commands can be submitted at all: io_uring may be disabled
// or filtered (containers), or the kernel may predate IORING_OP_URING_CMD.
bool uring_cmd_usable()
{
    struct io_uring ring;

    if (io_uring_queue_init(1, &ring, 0) < 0)
        return false;

    struct io_uring_probe *probe = io_uring_get_probe_ring(&ring);
    bool usable = probe && io_uring_opcode_supported(probe, IORING_OP_URING_CMD);

    if (probe)
        io_uring_free_probe(probe);
    io_uring_queue_exit(&ring);
    return usable;
}

} // namespace

void TestCounterWait(const EnumeratedDevice &dev)
{
    // The test raises its MSIs through a Blackhole firmware message.
    if (dev.type != Blackhole)
        return;

    if (!uring_cmd_usable()) {
        std::cout << "Skipping WAIT_COUNTER tests on " << dev.path << ": io_uring commands are not available.\n";
        return;
    }

    // A driver or kernel without the command, or a device without an interrupt.
    {
        Setup s(dev);
        s.ring.submit(s.fd(), make_wait(0));
        int r = s.ring.result(QUIET, "at its target");
        if (r == -EOPNOTSUPP) {
            std::cout << "Skipping WAIT_COUNTER tests on " << dev.path << ": not supported.\n";
            return;
        }
        expect_result(r, 0, "at its target");
    }

    VerifyAlreadyReached(dev);
    VerifyWakesOnMsi(dev, 0, 1, "woken by an MSI");
    VerifyWakesOnMsi(dev, 0xFFFFFFF0, 5, "woken by an MSI across wrap-around");
    VerifySeveralTargets(dev);
    VerifyMovedWithoutMsi(dev);
    VerifyTimesOut(dev);
    VerifyRejected(dev);
    VerifyPendingLimit(dev);
    VerifyCloseWhileWaiting(dev);
}

#else // !HAVE_LIBURING

void TestCounterWait(const EnumeratedDevice &dev)
{
    static bool said;

    if (dev.type == Blackhole && !said) {
        std::cout << "Skipping WAIT_COUNTER tests: ttkmd_test was built without liburing 2.2 or newer.\n";
        said = true;
    }
}

#endif // HAVE_LIBURING
