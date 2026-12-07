#include "config.h"
#include "gpio_chip_driver.h"
#include "gpio_counter.h"
#include "gpio_line.h"
#include "interruption_context.h"
#include <gtest/gtest.h>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstdarg>
#include <cstring>
#include <fcntl.h>
#include <linux/gpio.h>
#include <tuple>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <unistd.h>
using namespace std::chrono_literals;
namespace {
struct Fake {
    int readFd = -1, writeFd = -1, timerFd = -1, level = 0;
    bool irq = true, readError = false, queueAtInit = false;
    unsigned reads = 0;
    uint64_t ns = 60'000'000'000ULL, deadline = 0;
};
Fake* active;
}
extern "C" int clock_gettime(clockid_t id, timespec* ts) noexcept {
    if (active && id == CLOCK_MONOTONIC) {
        ts->tv_sec = active->ns / 1'000'000'000ULL;
        ts->tv_nsec = active->ns % 1'000'000'000ULL;
        return 0;
    }
    return syscall(SYS_clock_gettime, id, ts);
}
extern "C" int __real_timerfd_create(int, int);
extern "C" int __wrap_timerfd_create(int id, int flags) {
    int fd = __real_timerfd_create(id, flags);
    active->timerFd = fd;
    return fd;
}
extern "C" int __wrap_timerfd_settime(int fd, int flags, const itimerspec* spec, itimerspec*) {
    assert(active && fd == active->timerFd && flags == 0);
    uint64_t delay = spec->it_value.tv_sec * 1'000'000'000ULL + spec->it_value.tv_nsec;
    active->deadline = delay ? active->ns + delay : 0;
    return 0;
}
extern "C" int __wrap_ioctl(int fd, unsigned long op, ...) {
    assert(active);
    va_list ap; va_start(ap, op);
    switch (op) {
    case GPIO_GET_CHIPINFO_IOCTL: {
        auto* x = va_arg(ap, gpiochip_info*); x->lines = 16;
        strcpy(x->name, "gpiochip5"); strcpy(x->label, "mock"); break;
    }
    case GPIO_GET_LINEINFO_IOCTL: {
        auto* x = va_arg(ap, gpioline_info*); x->flags = 0; strcpy(x->name, "D13"); break;
    }
    case GPIO_GET_LINEEVENT_IOCTL: {
        auto* x = va_arg(ap, gpioevent_request*);
        if (!active->irq) { va_end(ap); errno = ENXIO; return -1; }
        x->fd = active->readFd;
        if (active->queueAtInit) {
            gpioevent_data event{};
            event.timestamp = active->ns;
            event.id = active->level ? GPIOEVENT_EVENT_RISING_EDGE : GPIOEVENT_EVENT_FALLING_EDGE;
            if (write(active->writeFd, &event, sizeof(event)) != sizeof(event)) std::abort();
            ++active->ns;
            active->queueAtInit = false;
        }
        break;
    }
    case GPIO_GET_LINEHANDLE_IOCTL: va_arg(ap, gpiohandle_request*)->fd = active->readFd; break;
    case GPIOHANDLE_GET_LINE_VALUES_IOCTL: {
        assert(fd == active->readFd);
        ++active->reads;
        if (active->readError) { va_end(ap); errno = EIO; return -1; }
        va_arg(ap, gpiohandle_data*)->values[0] = active->level; break;
    }
    default: va_end(ap); errno = EINVAL; return -1;
    }
    va_end(ap); return 0;
}
class PulseFixture : public testing::Test {
protected:
    Fake fake;
    std::unique_ptr<TGpioChipDriver> driver;
    PGpioLine line;
    static constexpr auto ChipPath = "./gpiochip___5";
    bool ownsChip = false;
    void Init(bool irq = true, int initialLevel = 0, EGpioEdge edge = EGpioEdge::RISING,
              std::chrono::microseconds debounce = 10ms, bool queueAtInit = false) {
        int fds[2]; ASSERT_EQ(pipe(fds), 0);
        fake.readFd = fds[0]; fake.writeFd = fds[1]; fake.irq = irq; fake.level = initialLevel;
        fake.queueAtInit = queueAtInit;
        active = &fake;
        TInterruptionContext::SetMonotonicClockForInterruptTimestamp();
        const int chipFd = open(ChipPath, O_CREAT | O_EXCL | O_RDWR, 0600);
        ASSERT_GE(chipFd, 0);
        ownsChip = true;
        close(chipFd);
        TGpioChipConfig chip(ChipPath);
        TGpioLineConfig config{};
        config.Name = "D13"; config.Offset = 12; config.Type = "water_meter";
        config.Direction = EGpioDirection::Input; config.InterruptEdge = edge; config.DebounceTimeout = debounce;
        chip.Lines.push_back(config);
        driver = std::make_unique<TGpioChipDriver>(chip);
        line = driver->MapLinesByOffset().at(12);
        Advance(1us);
    }
    void TearDown() override {
        driver.reset(); line.reset();
        if (ownsChip) unlink(ChipPath);
        if (fake.writeFd >= 0) close(fake.writeFd);
        active = nullptr; }
    void Advance(std::chrono::nanoseconds dt) { fake.ns += dt.count(); }
    void Dispatch(int fd) { ASSERT_GE(fd, 0); epoll_event e{}; e.data.fd = fd; driver->HandleInterrupt(TInterruptionContext(1, &e)); }
    void Batch(bool timerFirst) {
        epoll_event events[2]{};
        events[timerFirst ? 0 : 1].data.fd = fake.timerFd;
        events[timerFirst ? 1 : 0].data.fd = fake.readFd;
        driver->HandleInterrupt(TInterruptionContext(2, events));
    }
    void Expire() {
        ASSERT_GT(fake.deadline, 0u);
        if (fake.ns < fake.deadline) Advance(std::chrono::nanoseconds(fake.deadline - fake.ns));
        Dispatch(fake.timerFd);
    }
    void Queue(uint32_t id) { gpioevent_data e{}; e.id = id; e.timestamp = fake.ns; ASSERT_EQ(write(fake.writeFd, &e, sizeof(e)), static_cast<ssize_t>(sizeof(e))); }
    void Irq(int level) { fake.level = level; Queue(level ? GPIOEVENT_EVENT_RISING_EDGE : GPIOEVENT_EVENT_FALLING_EDGE); Dispatch(fake.readFd); }
    void Tick() {
        Advance(11ms);
        if (fake.deadline && fake.ns >= fake.deadline) {
            Dispatch(fake.timerFd);
        }
    }
    void Poll(int level) { fake.level = level; driver->PollLines(); }
    uint64_t Total() { return line->GetCounter()->GetCounts(); }
};
TEST_F(PulseFixture, PollBeforeQueuedIrq) {
    Init(); fake.level = 1; Queue(GPIOEVENT_EVENT_RISING_EDGE); Advance(1ms);
    driver->PollLines(); EXPECT_EQ(Total(), 0u);
    Dispatch(fake.readFd); Tick(); EXPECT_EQ(Total(), 1u);
}
TEST_F(PulseFixture, LostOpeningIrqNextClosingStillCounts) {
    Init(); Irq(1); Tick(); ASSERT_EQ(Total(), 1u);
    Poll(0); Tick(); ASSERT_EQ(Total(), 1u);
    Irq(1); Tick(); EXPECT_EQ(Total(), 2u);
}
TEST_F(PulseFixture, PollThenBounceWithoutCount) {
    Init(); Poll(1); Advance(2ms); Irq(0); Tick();
    EXPECT_EQ(Total(), 0u); EXPECT_EQ(line->GetValue(), 0);
}
TEST_F(PulseFixture, NormalIrqAndDuplicateDelivery) {
    Init(); Irq(1); Tick(); ASSERT_EQ(Total(), 1u);
    Irq(1); Tick(); EXPECT_EQ(Total(), 1u);
    Irq(0); Tick(); Irq(1); Tick(); EXPECT_EQ(Total(), 2u);
}
TEST_F(PulseFixture, PollWhileDebouncePending) {
    Init(); Irq(1); Advance(2ms); Poll(1); EXPECT_EQ(Total(), 0u);
    Tick(); EXPECT_EQ(Total(), 1u);
}
TEST_F(PulseFixture, InitialHighDoesNotCount) {
    Init(true, 1); Poll(1); Tick(); EXPECT_EQ(Total(), 0u);
    Irq(0); Tick(); Irq(1); Tick(); EXPECT_EQ(Total(), 1u);
}
TEST_F(PulseFixture, PollOnlyBaselineDoesNotCount) {
    Init(false); Poll(1); Advance(25ms); Poll(1);
    EXPECT_EQ(line->GetValue(), 1); EXPECT_EQ(Total(), 0u);
    Poll(0); EXPECT_EQ(line->GetValue(), 0);
}
TEST_F(PulseFixture, BothEdgesCount) {
    Init(true, 1, EGpioEdge::BOTH); Poll(1); Tick(); ASSERT_EQ(Total(), 0u);
    Irq(0); Tick(); Irq(1); Tick(); EXPECT_EQ(Total(), 2u);
}
TEST_F(PulseFixture, UnobservedOpeningCannotBeReconstructed) {
    Init(); Irq(1); Tick(); ASSERT_EQ(Total(), 1u);
    fake.level = 0; Advance(40ms); // No IRQ and no poll during the opening.
    Irq(1); Tick(); EXPECT_EQ(Total(), 1u);
}
TEST_F(PulseFixture, PhaseSweepAgainstIndependentPulseCount) {
    Init();
    unsigned reference = 0;
    for (auto offset : {-11ms, -5ms, -1ms, 0ms, 1ms, 5ms, 11ms}) {
        SCOPED_TRACE(offset.count());
        ++reference;
        if (offset < 0ms) { // Poll reads low before the physical edge.
            Poll(0); Advance(-offset); Irq(1);
        } else if (offset <= 5ms) { // GPIO event queued before the poll reads high.
            fake.level = 1; Queue(GPIOEVENT_EVENT_RISING_EDGE);
            Advance(offset); driver->PollLines(); Dispatch(fake.readFd);
        } else { // IRQ and debounce complete before polling.
            Irq(1); Tick(); Poll(1);
        }
        Tick(); EXPECT_EQ(Total(), reference);
        Irq(0); Tick();
        EXPECT_EQ(Total(), reference);
    }
}
TEST_F(PulseFixture, PollWithoutClosingIrqDoesNotInventPulse) {
    Init(); Poll(1); Tick(); EXPECT_EQ(Total(), 0u);
    Poll(0); Tick(); EXPECT_EQ(Total(), 0u);
    Irq(1); Tick(); EXPECT_EQ(Total(), 1u);
}
TEST_F(PulseFixture, RecoveryIsNotAnEdge) {
    Init(); fake.readError = true; Poll(0); fake.readError = false;
    Poll(1); Tick(); EXPECT_EQ(Total(), 0u);
    Irq(0); Tick(); Irq(1); Tick(); EXPECT_EQ(Total(), 1u);
}

// For an IRQ-capable counter, both error paths invalidate any armed window.
// A recovery snapshot is not a transition; queued pre-baseline records are discarded.
class RecoveryFixture : public PulseFixture, public testing::WithParamInterface<bool> {};
TEST_P(RecoveryFixture, PendingTimerAndQueuedIrqsAcrossReadError) {
    Init(); Irq(1); ASSERT_GT(fake.deadline, 0u);
    fake.level = 0; Queue(GPIOEVENT_EVENT_FALLING_EDGE);
    fake.level = 1; Queue(GPIOEVENT_EVENT_RISING_EDGE);
    fake.readError = true;
    if (GetParam()) Dispatch(fake.readFd); else driver->PollLines();
    ASSERT_FALSE(line->GetError().empty());
    EXPECT_EQ(fake.deadline, 0u);
    Advance(20ms); Dispatch(fake.timerFd); EXPECT_EQ(Total(), 0u);
    fake.readError = false;
    if (GetParam()) Dispatch(fake.readFd); else driver->PollLines();
    EXPECT_TRUE(line->GetError().empty());
    EXPECT_EQ(line->GetValue(), 1);
    EXPECT_EQ(line->GetValueUnfiltered(), 1);
    // Change the live level without dispatching a fresh edge: pre-recovery records
    // must not read it, even when their reported edge differs from the snapshot.
    fake.level = 0;
    const auto reads = fake.reads;
    Batch(true); EXPECT_EQ(fake.reads, reads);
    EXPECT_EQ(fake.deadline, 0u); EXPECT_EQ(line->GetValue(), 1); EXPECT_EQ(Total(), 0u);
    Advance(1us); Irq(0); Expire(); Irq(1); Expire(); EXPECT_EQ(Total(), 1u);
}
INSTANTIATE_TEST_SUITE_P(PollAndIrq, RecoveryFixture, testing::Bool());

class BatchFixture : public PulseFixture, public testing::WithParamInterface<bool> {};
TEST_P(BatchFixture, ReadyTimerWithOppositeQueuedEdge) {
    Init(); Irq(1); Advance(8ms);
    fake.level = 0; Queue(GPIOEVENT_EVENT_FALLING_EDGE);
    Advance(3ms); Batch(GetParam());
    EXPECT_EQ(line->GetValue(), 0); EXPECT_EQ(Total(), 0u);
    Expire(); EXPECT_EQ(Total(), 0u); EXPECT_EQ(fake.deadline, 0u);
    Irq(1); Expire(); EXPECT_EQ(Total(), 1u);
}
TEST_P(BatchFixture, RearmAndMultipleQueuedRecords) {
    Init(); Irq(1); Advance(8ms);
    fake.level = 0; Queue(GPIOEVENT_EVENT_FALLING_EDGE); Advance(2ms);
    fake.level = 1; Queue(GPIOEVENT_EVENT_RISING_EDGE); Advance(2ms);
    Queue(GPIOEVENT_EVENT_RISING_EDGE);
    // The sample taken while draining is the actual level, not the record's edge.
    // A real 4 ms excursion must not create another stable falling/rising pair.
    const auto reads = fake.reads;
    Advance(2ms); Batch(GetParam());
    EXPECT_EQ(fake.reads - reads, 3u);
    EXPECT_EQ(Total(), 0u); ASSERT_GT(fake.deadline, fake.ns);
    Advance(3ms); Dispatch(fake.timerFd); EXPECT_EQ(Total(), 0u);
    Expire(); EXPECT_EQ(Total(), 1u);
    Dispatch(fake.timerFd); EXPECT_EQ(Total(), 1u);
}
TEST_P(BatchFixture, LaterEdgeDoesNotEraseAStablePulse) {
    Init(); Irq(1); Advance(12ms);
    fake.level = 0; Queue(GPIOEVENT_EVENT_FALLING_EDGE);
    Batch(GetParam()); EXPECT_EQ(Total(), 1u);
    Expire(); EXPECT_EQ(line->GetValue(), 0); EXPECT_EQ(Total(), 1u);
}
INSTANTIATE_TEST_SUITE_P(BothOrders, BatchFixture, testing::Bool());

class DirectionFixture : public PulseFixture, public testing::WithParamInterface<EGpioEdge> {};
TEST_P(DirectionFixture, PollBeforeIrqAndDuringDebounce) {
    const auto edge = GetParam();
    const int initial = edge == EGpioEdge::FALLING;
    Init(true, initial, edge);
    for (unsigned pass = 0; pass < 2; ++pass) {
        const auto before = Total();
        fake.level = !initial;
        Queue(fake.level ? GPIOEVENT_EVENT_RISING_EDGE : GPIOEVENT_EVENT_FALLING_EDGE);
        if (pass) Dispatch(fake.readFd);
        Poll(!initial);
        EXPECT_EQ(Total(), before); EXPECT_EQ(line->GetValue(), initial);
        if (!pass) Dispatch(fake.readFd);
        Tick(); EXPECT_EQ(Total(), before + 1);
        Poll(!initial); Irq(!initial); Tick(); EXPECT_EQ(Total(), before + 1);
        Irq(initial); Tick(); EXPECT_EQ(Total(), before + (edge == EGpioEdge::BOTH ? 2 : 1));
    }
}
TEST_P(DirectionFixture, ZeroDebounceCommitsExactlyOnce) {
    const auto edge = GetParam();
    const int initial = edge == EGpioEdge::FALLING;
    Init(true, initial, edge, 0us);
    Irq(!initial); EXPECT_EQ(Total(), 0u); ASSERT_GT(fake.deadline, fake.ns);
    Expire(); EXPECT_EQ(Total(), 1u);
    Irq(!initial); Expire(); EXPECT_EQ(Total(), 1u);
    Irq(initial); Expire(); EXPECT_EQ(Total(), edge == EGpioEdge::BOTH ? 2u : 1u);
}
INSTANTIATE_TEST_SUITE_P(ConfiguredEdges, DirectionFixture,
                         testing::Values(EGpioEdge::RISING, EGpioEdge::FALLING, EGpioEdge::BOTH));

class StartupFixture : public PulseFixture, public testing::WithParamInterface<std::tuple<bool, bool>> {};
TEST_P(StartupFixture, InitialLevelAndQueuedEventAreNotPulses) {
    const auto [high, queued] = GetParam();
    Init(true, high, EGpioEdge::BOTH, 10ms, queued);
    EXPECT_EQ(line->GetValue(), high); EXPECT_EQ(line->GetValueUnfiltered(), high);
    fake.level = !high;
    const auto reads = fake.reads;
    Dispatch(fake.readFd);
    EXPECT_EQ(fake.reads, reads); EXPECT_EQ(fake.deadline, 0u); EXPECT_EQ(Total(), 0u);
    Irq(!high); Tick(); EXPECT_EQ(Total(), 1u);
}
INSTANTIATE_TEST_SUITE_P(BothLevelsAndQueueStates, StartupFixture,
                         testing::Combine(testing::Bool(), testing::Bool()));

TEST_F(PulseFixture, FlowNormalIrqOneSecond) {
    Init(); Irq(1); Tick(); Irq(0); Tick(); Advance(978ms);
    Irq(1); Tick();
    EXPECT_EQ(Total(), 2u);
    EXPECT_NEAR(line->GetCounter()->GetCurrent(), 3600.0, 0.02);
}
TEST_F(PulseFixture, FlowMixedPollIrqOneSecond) {
    Init(); Irq(1); Tick(); Irq(0); Tick(); Advance(978ms);
    fake.level = 1; Queue(GPIOEVENT_EVENT_RISING_EDGE);
    driver->PollLines(); Dispatch(fake.readFd); Tick();
    EXPECT_EQ(Total(), 2u);
    EXPECT_NEAR(line->GetCounter()->GetCurrent(), 3600.0, 0.02);
}
TEST_F(PulseFixture, FlowMixedPollIrqDelayedDelivery) {
    Init(); Irq(1); Tick(); Irq(0); Tick(); Advance(978ms);
    fake.level = 1; Queue(GPIOEVENT_EVENT_RISING_EDGE);
    driver->PollLines(); Advance(5ms); Dispatch(fake.readFd); Tick();
    EXPECT_EQ(Total(), 2u);
    EXPECT_NEAR(line->GetCounter()->GetCurrent(), 3600.0 / 1.005, 0.02);
}
