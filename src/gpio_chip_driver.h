#pragma once

#include "declarations.h"
#include "types.h"

#include <chrono>
#include <functional>
#include <unordered_map>
#include <vector>

using TGpioLinesByOffsetMap = std::unordered_map<uint32_t, PGpioLine>;

class TGpioChipDriver
{
    using TGpioLines = std::vector<PGpioLine>;
    using TGpioLinesMap = std::unordered_map<int, TGpioLines>;
    using TGpioTimersMap = std::unordered_map<int, TGpioLines>;
    using TGpioLinesByOffsetMap = std::unordered_map<uint32_t, PGpioLine>;

    TGpioLinesByOffsetMap InitiallyDisconnectedLines;
    TGpioTimersMap Timers;
    PGpioChip Chip;
    bool AddedToEpoll;
    using TClock = std::chrono::steady_clock;
    std::unordered_map<int, TClock::time_point> CounterBaselines; // keyed by GPIO fd
    std::unordered_map<int, TClock::time_point> CounterDeadlines; // keyed by timer fd

    void ArmCounterTimer(const PGpioLine&);
    void CancelCounterTimer(const PGpioLine&);
    void SetCounterBaseline(const PGpioLine&, bool level);
    void SetReadError(const PGpioLine&);

public:
    using TGpioLineHandler = std::function<void(const PGpioLine&)>;

    explicit TGpioChipDriver(const TGpioChipConfig&);
    explicit TGpioChipDriver();
    ~TGpioChipDriver();

    TGpioLinesByOffsetMap MapLinesByOffset() const;
    const TGpioLinesByOffsetMap& MapInitiallyDisconnectedLinesByOffset() const;

    void AddToEpoll(int epfd);
    bool HandleInterrupt(const TInterruptionContext&);

    int CreateIntervalTimer();
    void SetIntervalTimer(int tfd, std::chrono::microseconds intervalUs);

    bool PollLines();

    void ForEachLine(const TGpioLineHandler&) const;

private:
    bool ReleaseLineIfUsed(const PGpioLine&);
    bool TryListenLine(const PGpioLine&);
    bool InitOutput(const PGpioLine&, uint8_t);
    bool FlushMcp23xState(const PGpioLine&);
    bool InitInputInterrupts(const PGpioLine&);
    bool InitLinesPolling(uint32_t flags, const TGpioLines& lines);

    void PollLinesValues(const TGpioLines&);
    virtual void ReadLinesValues(const TGpioLines&);

    virtual void ReListenLine(PGpioLine);
    virtual void ReInitOutput(PGpioLine);
    void ReadInputValues();

    bool HandleTimerInterrupt(const PGpioLine&);
    bool HandleGpioInterrupt(const PGpioLine& line, const TInterruptionContext& ctx);

protected:
    TGpioLinesMap Lines;
    void AutoDetectInterruptEdges();
};

#define FOR_EACH_LINE(driver, line) driver->ForEachLine([&](const PGpioLine & line)
