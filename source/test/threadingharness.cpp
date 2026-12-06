/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *****************************************************************************/

#include "threading.h"

#include <cstdio>

using namespace X265_NS;

namespace {

class CounterWait : public Thread
{
public:
    ThreadSafeInteger counter;
    std::atomic<bool> stopped{false};
    Event checked;
    Event finished;
    int result{-1};

    void threadMain() override
    {
        result = counter.waitForChange(0, [this] {
            bool inputEnded = stopped.load();
            checked.trigger();
            return inputEnded;
        });
        finished.trigger();
    }
};

bool checkCounterWait(bool stopBeforeWait, bool publishFrame)
{
    CounterWait test;
    if (stopBeforeWait)
    {
        if (publishFrame)
            test.counter.incr();
        test.stopped.store(true);
        test.counter.poke();
    }
    if (!test.start())
        return false;

    bool timedOut = false;
    if (!stopBeforeWait)
    {
        timedOut = test.checked.timedWait(5000);
        if (publishFrame)
            test.counter.incr();
        else
        {
            test.stopped.store(true);
            test.counter.poke();
        }
    }
    if (test.finished.timedWait(5000))
    {
        timedOut = true;
        test.counter.set(2);
    }
    test.stop();
    if (timedOut || test.result != (publishFrame ? 1 : 0))
    {
        std::fprintf(stderr, "Counter wait failed (stop before wait=%d, frame=%d, timeout=%d, result=%d)\n",
                     stopBeforeWait, publishFrame, timedOut, test.result);
        return false;
    }
    return true;
}

} // namespace

bool testThreading()
{
    return checkCounterWait(true, false) && checkCounterWait(false, false) &&
           checkCounterWait(false, true) && checkCounterWait(true, true);
}
