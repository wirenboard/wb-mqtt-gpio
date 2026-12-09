#include "config.h"
#include "gpio_chip_driver.h"
#include "gpio_counter.h"
#include "gpio_line.h"
#include <gtest/gtest.h>
#include <sys/timerfd.h>

using namespace std::chrono_literals;

class TPollCounterTest: public testing::Test
{
protected:
    TGpioChipDriver Driver;
    PGpioLine Line;
    TTimePoint Edge = std::chrono::steady_clock::now();

    void SetUp()
    {
        TGpioLineConfig config;
        config.Name = "testline";
        config.Type = "water_meter";
        config.InterruptEdge = EGpioEdge::RISING;
        config.DebounceTimeout = 10ms;
        Line = std::make_shared<TGpioLine>(config);
        Line->SetInterruptSupport(EInterruptSupport::YES);
        Line->SetTimerFd(timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK));
    }
};

TEST_F(TPollCounterTest, poll_before_queued_irq)
{
    Driver.HandlePolledInputValue(Line, 1, Edge + 1ms, false);

    // The queued IRQ of the same edge, as HandleGpioInterrupt handles it
    Line->SetCachedValueUnfiltered(1);
    Line->HandleInterrupt(Edge);

    ASSERT_TRUE(Line->UpdateIfStable(Edge + 12ms));
    EXPECT_EQ(Line->GetCounter()->GetCounts(), 1);
}

TEST_F(TPollCounterTest, poll_without_irq)
{
    Driver.HandlePolledInputValue(Line, 1, Edge, false);
    ASSERT_TRUE(Line->UpdateIfStable(Edge + 11ms));
    Driver.HandlePolledInputValue(Line, 1, Edge + 500ms, false);
    ASSERT_TRUE(Line->UpdateIfStable(Edge + 511ms));
    EXPECT_EQ(Line->GetCounter()->GetCounts(), 1);
}
