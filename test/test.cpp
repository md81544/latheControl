#include "approachticks.h"
#include "backlash.h"
#include "boltholes.h"
#include "calculator.h"
#include "commands.h"
#include "configreader.h"
#include "droserial.h"
#include "joystick.h"
#include "keycodes.h"
#include "linearscale.h"
#include "menu.h"
#include "mockgpio.h"
#include "model.h"
#include "motionsequence.h"
#include "multipass.h"
#include "radius.h"
#include "rotaryencoder.h"
#include "scale.h"
#include "soundcues.h"
#include "steppermotor.h"
#include "threadpitches.h"
#include "toollibrary.h"

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#define CATCH_CONFIG_MAIN
#include "catch.hpp"

namespace {

// A minimal IGpio with a controllable clock and no background threads, so
// tests can drive callbacks directly and deterministically. Each getTick()
// call advances time by 1µs, so code which spins on getTick() terminates.
class FakeTickGpio final : public mgo::IGpio {
public:
    explicit FakeTickGpio(uint32_t startTick)
        : m_tick(startTick)
    {
    }
    int addMotor(int, int, int) override
    {
        return 0;
    }
    void setStepPin(int, mgo::PinState) override { }
    void setReversePin(int, mgo::PinState) override { }
    void setEnablePin(int, mgo::PinState) override { }
    void setRotaryEncoderCallback(int, int, void (*)(int, int, uint32_t, void*), void*) override { }
    void setLinearScaleAxis1Callback(int, int, void (*)(int, int, uint32_t, void*), void*) override
    {
    }
    void delayMicroSeconds(long usecs) override
    {
        m_tick += static_cast<uint32_t>(usecs);
    }
    uint32_t getTick() override
    {
        return m_tick++;
    }
    void setInputPin(int, bool) override { }
    mgo::PinState readPin(int) override
    {
        return mgo::PinState::high;
    }
    void scaleGoToPositionMm(double) override { }
    void scaleSetSpeedStepsPerSec(double) override { }
    void scaleStop() override { }
    uint32_t peekTick() const
    {
        return m_tick;
    }

private:
    std::atomic<uint32_t> m_tick;
};

constexpr int RE_PIN_A = 23;
constexpr int RE_PIN_B = 24;

// Feed one full quadrature cycle (in the encoder's "normal" direction) whose
// pin A rising edge is at the given tick
void feedEncoderPulse(mgo::RotaryEncoder& re, uint32_t tick)
{
    re.callback(RE_PIN_B, 1, tick - 6'000);
    re.callback(RE_PIN_A, 1, tick);
    re.callback(RE_PIN_B, 0, tick + 2'000);
    re.callback(RE_PIN_A, 0, tick + 4'000);
}

// Waits (up to a time limit) for a condition to become true
template <typename F>
bool waitFor(F condition, std::chrono::milliseconds limit = std::chrono::milliseconds(1'000))
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!condition()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// Runs the model's updates (as the controller's tick does) until any motion
// sequence (e.g. a taper's backlash take-up) has finished and both motors
// have stopped, as seen on two updates in a row. (An axis synchronised to
// another, as X is in a taper, can be stopped for a moment between its moves
// while still catching up.) Returns false if that took too long
bool runUntilStopped(mgo::Model& model)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool stoppedBefore = false;
    for (;;) {
        model.checkStatus();
        const bool stopped = !model.isMotionSequenceRunning() && !model.isMotorRunning(1)
            && !model.isMotorRunning(2);
        if (stopped && stoppedBefore) {
            return true;
        }
        stoppedBefore = stopped;
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

} // end anonymous namespace

TEST_CASE("Stepper: Step once")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.setRpm(500.0);
    motor.goToStep(3);
    motor.wait();

    REQUIRE(motor.getCurrentStep() == 3);
}

TEST_CASE("Stepper: Stop motor")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    // High number of steps:
    motor.setRpm(500.0);
    motor.goToStep(1'000'000);
    gpio.delayMicroSeconds(1'000);
    REQUIRE(motor.isRunning());
    motor.stop();
    motor.wait();
    REQUIRE(!motor.isRunning());
    REQUIRE(motor.getCurrentStep() > 0);
}

TEST_CASE("Stepper: Follow a moving target")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.setRpm(500.0);
    std::atomic<long> target { 0 };
    motor.followTo(1'000, [&target] { return target.load(); });
    REQUIRE(motor.isRunning());
    REQUIRE(motor.isFollowing());
    const auto at = [&motor](long step) {
        return waitFor([&motor, step] { return motor.getCurrentStep() == step; });
    };
    // It follows the target, forwards and back, still running when it's there
    target = 100;
    REQUIRE(at(100));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(motor.getCurrentStep() == 100);
    REQUIRE(motor.isRunning());
    target = 40;
    REQUIRE(at(40));
    // goToStep() is ignored meanwhile
    motor.goToStep(500);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(motor.getCurrentStep() == 40);
    // The target is kept between the start and the end...
    target = -50;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(motor.getCurrentStep() == 0);
    REQUIRE(motor.isRunning());
    // ...and following ends at the end
    target = 2'000;
    REQUIRE(waitFor([&motor] { return !motor.isRunning(); }));
    REQUIRE(motor.getCurrentStep() == 1'000);
    REQUIRE(!motor.isFollowing());
    // (After which it moves normally again)
    motor.goToStep(990);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 990);
}

TEST_CASE("Stepper: Stop while following")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.setRpm(500.0);
    std::atomic<long> target { 50 };
    motor.followTo(-1'000, [&target] { return target.load(); }); // (backwards)
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(motor.getCurrentStep() == 0); // (50 is beyond the start)
    target = -30;
    REQUIRE(waitFor([&motor] { return motor.getCurrentStep() == -30; }));
    motor.stop();
    REQUIRE(!motor.isRunning());
    REQUIRE(!motor.isFollowing());
    target = -60;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(motor.getCurrentStep() == -30);

    // It won't start following while running, or to where it is already
    motor.goToStep(100'000);
    motor.followTo(-1'000, [] { return -1'000L; });
    REQUIRE(!motor.isFollowing());
    motor.stop();
    motor.followTo(motor.getCurrentStep(), [] { return 0L; });
    REQUIRE(!motor.isFollowing());
}

TEST_CASE("Stepper: Stop stopped motor")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.stop();
    motor.wait();
    REQUIRE(!motor.isRunning());
}

TEST_CASE("Stepper: Move then move again")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.setRpm(500.0);
    motor.goToStep(50);
    motor.wait();
    motor.goToStep(100);
    motor.wait();
    motor.goToStep(150);
    motor.wait();
    REQUIRE(!motor.isRunning());
    REQUIRE(motor.getCurrentStep() == 150);
}

TEST_CASE("Stepper: Forward and reverse")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.setRpm(500.0);
    motor.goToStep(100);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 100);
    motor.goToStep(50); // This is a reverse now
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 50);
}

TEST_CASE("Stepper: Check direction")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.setRpm(500.0);
    REQUIRE(motor.getDirection() == mgo::Direction::forward);
    motor.goToStep(100);
    motor.wait();
    REQUIRE(motor.getDirection() == mgo::Direction::forward);
    motor.goToStep(50); // This is a reverse now
    motor.wait();
    REQUIRE(motor.getDirection() == mgo::Direction::reverse);
    motor.goToStep(100);
    motor.wait();
    REQUIRE(motor.getDirection() == mgo::Direction::forward);
}

TEST_CASE("Stepper: RPM")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.setRpm(60);
    // That's one revolution per second, and we've set steps per
    // revolution to be 1000, so delay (which is used TWICE per
    // thread loop), should be 500 usecs
    REQUIRE(motor.getDelay() == 500);
    motor.setRpm(120);
    REQUIRE(motor.getDelay() == 250);
    motor.setRpm(2'000);
    REQUIRE(motor.getDelay() == 15);
    motor.setRpm(1);
    REQUIRE(motor.getDelay() == 30'000);
}

TEST_CASE("Stepper: RPM Limits")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.setRpm(0);
    motor.goToStep(10); // Shouldn't take infinite time :)
    motor.wait();
    motor.setRpm(9'999'999); // bit too fast :)
    REQUIRE(motor.getDelay() > 5);
}

TEST_CASE("Stepper: Change target step while busy")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.setRpm(2'000);
    motor.goToStep(1'000);
    motor.goToStep(2'000);
    motor.wait();
    // Check the second "go to" was ignored
    REQUIRE(motor.getCurrentStep() == 1'000);
}

TEST_CASE("Stepper: Rotary Encoder RPM")
{
    mgo::MockGpio gpio(false);
    mgo::RotaryEncoder re(gpio, 23, 24, 2000, 35.f / 30.f);
    while (re.warmingUp()) {
        gpio.delayMicroSeconds(1'000);
    }
    gpio.delayMicroSeconds(2'000'000);
    REQUIRE(re.getRpm() > 0.f);
}

TEST_CASE("Stepper: Check backlash compensation")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    // Set backlash compensation. This sets our backlash slop to be ten
    // steps which means if we move one step in a positive manner the
    // motor should really have to move eleven "real" steps
    motor.setRpm(500.0);
    motor.setBacklashCompensation(10, 0);
    motor.goToStep(1);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 1);
    REQUIRE(motor.getCurrentStepWithoutBacklashCompensation() == 11);

    // Now we are at the far end of the backlash "window" so moving the next
    // one step should only move one "real" step
    motor.goToStep(2);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 2);
    REQUIRE(motor.getCurrentStepWithoutBacklashCompensation() == 12);

    // Now as we are pushed up against one end of the backlash window, if
    // we want to move BACK one step, the motor will actually need to do
    // another eleven steps:
    motor.goToStep(1);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 1);
    REQUIRE(motor.getCurrentStepWithoutBacklashCompensation() == 1);
}

TEST_CASE("Stepper: the backlash compensation changed while running")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.setRpm(500.0);
    motor.setBacklashCompensation(10, 0);
    motor.goToStep(1);
    motor.wait();
    REQUIRE(motor.getCurrentStepWithoutBacklashCompensation() == 11);

    // Taken up positively: it stays that way, and nothing moves
    motor.resizeBacklashCompensation(20);
    REQUIRE(motor.getCurrentStep() == 1);
    REQUIRE(motor.getCurrentStepWithoutBacklashCompensation() == 11);
    // A reversal now takes up the new amount
    motor.goToStep(0);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 0);
    REQUIRE(motor.getCurrentStepWithoutBacklashCompensation() == 11 - 21);

    // Taken up negatively: likewise, made smaller
    motor.resizeBacklashCompensation(5);
    REQUIRE(motor.getCurrentStep() == 0);
    motor.goToStep(2);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 2);
    REQUIRE(motor.getCurrentStepWithoutBacklashCompensation() == -10 + 7);

    // From none, the slack is on the side the last move went (positive here)
    mgo::StepperMotor none(gpio, 1, 0, 0, 1'000, 1.0, 10'000.0);
    none.setRpm(500.0);
    none.goToStep(3);
    none.wait();
    none.resizeBacklashCompensation(10);
    none.goToStep(4);
    none.wait();
    REQUIRE(none.getCurrentStepWithoutBacklashCompensation() == 4);
    none.goToStep(3);
    none.wait();
    REQUIRE(none.getCurrentStepWithoutBacklashCompensation() == 4 - 11);
}

TEST_CASE("Stepper: Check motor speed ramping")
{
    mgo::MockGpio gpio(false);
    double maxSpeed = 1'000.0; // mm/sec, not rpm
    long stepsPerRev = 4'000;
    double conversionFactor = 0.0005;
    double maxRpm = maxSpeed / conversionFactor / stepsPerRev;
    mgo::StepperMotor motor(gpio, 0, 0, 0, stepsPerRev, conversionFactor, maxRpm);
    motor.setSpeed(maxSpeed);
    motor.goToStep(999'999'999);
    // Motor should not be at full speed immediately:
    double previousRampedRpm = 0.0;
    for (int n = 0; n < 5; ++n) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        double rampedSpeed = motor.getRampedSpeed();
        REQUIRE(rampedSpeed < maxSpeed);
        REQUIRE(rampedSpeed > previousRampedRpm);
        previousRampedRpm = rampedSpeed;
    }
}

TEST_CASE("Stepper: a ramped move's first step is at the ramp's starting speed")
{
    mgo::MockGpio gpio(false);
    // (1000 steps per revolution, so the delay is 30000 / rpm)
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 1'000.0);
    motor.setRpm(1'000.0);
    // Not at full speed (a delay of 30), but where the ramp starts: 40% of it
    REQUIRE(motor.getDelay() == 75);
    // Slowing down doesn't ramp, so it's at once
    motor.setRpm(100.0);
    REQUIRE(motor.getDelay() == 300);
    // Nor does speeding up to below where a ramp starts
    motor.setRpm(200.0);
    REQUIRE(motor.getDelay() == 150);
    // With ramping off, full speed at once
    motor.enableRamping(false);
    motor.setRpm(1'000.0);
    REQUIRE(motor.getDelay() == 30);
}

namespace {
// An IGpio whose clock only moves when it's read (by a microsecond each
// time), and which records the clock at each step pulse. With only the motor
// thread reading it, the gaps between step pulses are the motor's step
// periods, however promptly the thread runs, so tests can check speeds
// without depending on real time
class StepTimingGpio final : public mgo::IGpio {
public:
    int addMotor(int, int, int) override
    {
        return 0;
    }
    void setStepPin(int, mgo::PinState state) override
    {
        if (state == mgo::PinState::high) {
            std::lock_guard lock(m_mtx);
            m_stepTicks.push_back(m_tick);
        }
    }
    void setReversePin(int, mgo::PinState) override { }
    void setEnablePin(int, mgo::PinState) override { }
    void setRotaryEncoderCallback(int, int, void (*)(int, int, uint32_t, void*), void*) override { }
    void setLinearScaleAxis1Callback(int, int, void (*)(int, int, uint32_t, void*), void*) override
    {
    }
    void delayMicroSeconds(long usecs) override
    {
        m_tick += static_cast<uint32_t>(usecs);
    }
    uint32_t getTick() override
    {
        return m_tick++;
    }
    void setInputPin(int, bool) override { }
    mgo::PinState readPin(int) override
    {
        return mgo::PinState::high;
    }
    void scaleGoToPositionMm(double) override { }
    void scaleSetSpeedStepsPerSec(double) override { }
    void scaleStop() override { }
    // The gaps between the step pulses since the last call
    std::vector<uint32_t> takeStepGaps()
    {
        std::lock_guard lock(m_mtx);
        std::vector<uint32_t> gaps;
        for (std::size_t n = 1; n < m_stepTicks.size(); ++n) {
            gaps.push_back(m_stepTicks[n] - m_stepTicks[n - 1]);
        }
        m_stepTicks.clear();
        return gaps;
    }

private:
    std::atomic<uint32_t> m_tick { 0 };
    std::mutex m_mtx;
    std::vector<uint32_t> m_stepTicks;
};

// Waits (in real time, so as not to move the fake clock) for a motor to stop
void waitForMotor(const mgo::StepperMotor& motor)
{
    while (motor.isRunning()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
}

TEST_CASE("Stepper: the backlash is taken up at its own speed and then the ramp starts")
{
    StepTimingGpio gpio;
    // 1000 steps per revolution and 1 unit per step, so a speed of S
    // units/min is S/1000 rpm, and a step period is (2 x 30000 / rpm) µs
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 1'000.0);
    motor.setBacklashCompensation(10, 0); // (taken up in the negative direction)
    motor.setBacklashTakeUpSpeed(100'000.0); // 100 rpm: a period of 600µs
    // Full speed is 1000 rpm, so the ramp starts at 400 rpm: a period of 150µs
    motor.setRpm(1'000.0);

    SECTION("A reversal takes up the backlash slowly")
    {
        motor.goToStep(20);
        waitForMotor(motor);
        REQUIRE(motor.getCurrentStep() == 20);
        REQUIRE(motor.getCurrentStepWithoutBacklashCompensation() == 30);
        const auto gaps = gpio.takeStepGaps();
        REQUIRE(gaps.size() == 29);
        // The ten take-up steps (the gaps after each of them) at 100 rpm.
        // (The clock also moves a microsecond or so on each read outside
        // the spinning)
        for (std::size_t n = 0; n < 10; ++n) {
            INFO("take-up step " << n + 1);
            REQUIRE(gaps[n] >= 600);
            REQUIRE(gaps[n] < 620);
        }
        // Then the move ramps up from its starting speed, 400 rpm, as from
        // rest (with the default ramp, by 0.1 rpm a step: still about 150µs)
        for (std::size_t n = 10; n < gaps.size(); ++n) {
            INFO("step " << n + 1);
            REQUIRE(gaps[n] >= 148);
            REQUIRE(gaps[n] < 160);
        }
    }

    SECTION("A move the same way as the last isn't slowed")
    {
        motor.goToStep(-10);
        waitForMotor(motor);
        REQUIRE(motor.getCurrentStepWithoutBacklashCompensation() == -10);
        for (const auto gap : gpio.takeStepGaps()) {
            REQUIRE(gap < 160);
        }
    }

    SECTION("A move slower than the take-up keeps its own speed")
    {
        motor.setRpm(50.0); // A period of 1200µs
        motor.goToStep(5);
        waitForMotor(motor);
        REQUIRE(motor.getCurrentStepWithoutBacklashCompensation() == 15);
        for (const auto gap : gpio.takeStepGaps()) {
            REQUIRE(gap >= 1'200);
            REQUIRE(gap < 1'220);
        }
    }

    SECTION("Without a take-up speed, the take-up goes at the move's speed")
    {
        motor.setBacklashTakeUpSpeed(0.0);
        motor.goToStep(20);
        waitForMotor(motor);
        for (const auto gap : gpio.takeStepGaps()) {
            REQUIRE(gap < 160);
        }
    }
}

TEST_CASE("Stepper: deceleration ramping slows a move down to its target")
{
    StepTimingGpio gpio;
    // 1000 steps per revolution, so a step period is (2 x 30000 / rpm) µs. The
    // ramp starts at 400 rpm (a period of 150µs) and, at 100 ("fastest"),
    // changes by 0.1 rpm a step
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 1'000.0, 100.0);
    motor.setDecelerationRamping(100.0);

    SECTION("A long move speeds up, runs at full speed, and slows down")
    {
        motor.setRpm(1'000.0); // A period of 60µs
        motor.goToStep(20'000);
        waitForMotor(motor);
        REQUIRE(motor.getCurrentStep() == 20'000);
        const auto gaps = gpio.takeStepGaps();
        REQUIRE(gaps.size() == 19'999);
        // At full speed in the middle
        REQUIRE(gaps[10'000] < 64);
        // Slowing down over the last 6000 steps (600 rpm at 0.1 a step)
        REQUIRE(gaps[gaps.size() - 6'100] < 64);
        REQUIRE(gaps[gaps.size() - 3'000] > 70);
        REQUIRE(gaps[gaps.size() - 3'000] < 100);
        // Ending at the ramp's starting speed
        REQUIRE(gaps.back() >= 148);
        REQUIRE(gaps.back() < 160);
        // and never speeding up again once it's slowing
        for (std::size_t n = gaps.size() - 5'900; n < gaps.size(); ++n) {
            INFO("step " << n + 1);
            REQUIRE(gaps[n] + 3 >= gaps[n - 1]);
        }
    }

    SECTION("A short move speeds up then slows down, never reaching full speed")
    {
        motor.setRpm(1'000.0);
        motor.goToStep(2'000);
        waitForMotor(motor);
        REQUIRE(motor.getCurrentStep() == 2'000);
        const auto gaps = gpio.takeStepGaps();
        // Fastest halfway: up by 0.1 rpm a step for 1000 steps, to 500 rpm (a
        // period of 120µs), then down again
        const auto fastest = *std::min_element(gaps.begin(), gaps.end());
        REQUIRE(fastest >= 120);
        REQUIRE(fastest < 124);
        const auto fastestAt = std::min_element(gaps.begin(), gaps.end()) - gaps.begin();
        // (The delay is in whole µs, so the fastest few periods are equal)
        REQUIRE(std::abs(fastestAt - 1'000) < 100);
        REQUIRE(gaps.back() >= 148);
        REQUIRE(gaps.back() < 160);
    }

    SECTION("A move no faster than the ramp's start isn't slowed")
    {
        motor.setRpm(200.0); // A period of 300µs
        motor.goToStep(500);
        waitForMotor(motor);
        for (const auto gap : gpio.takeStepGaps()) {
            REQUIRE(gap >= 300);
            REQUIRE(gap < 310);
        }
    }

    SECTION("Without deceleration ramping, a move stops dead from full speed")
    {
        motor.setDecelerationRamping(0.0);
        motor.setRpm(1'000.0);
        motor.goToStep(20'000);
        waitForMotor(motor);
        REQUIRE(gpio.takeStepGaps().back() < 64);
    }
}

TEST_CASE("Stepper: a speed changed during a move ramps from the speed it's going at")
{
    StepTimingGpio gpio;
    // (As above: a period of 60000 / rpm µs, and the ramp starts at 400 rpm)
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 1'000.0, 100.0);
    const auto waitForStep = [&motor](long step) {
        while (motor.getCurrentStep() < step) {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    };
    const auto stop = [&motor] {
        motor.stop();
        waitForMotor(motor);
    };

    SECTION("Raising it never slows the motor")
    {
        motor.setRpm(600.0); // A period of 100µs, reached after 2000 steps
        motor.goToStep(100'000'000);
        waitForStep(5'000);
        gpio.takeStepGaps();
        motor.setRpm(1'000.0);
        waitForStep(motor.getCurrentStep() + 6'000);
        stop();
        const auto gaps = gpio.takeStepGaps();
        REQUIRE(*std::max_element(gaps.begin(), gaps.end()) < 110);
        REQUIRE(gaps.back() < 66);
    }

    SECTION("Lowering it slows down gradually, with deceleration ramping")
    {
        motor.setDecelerationRamping(100.0);
        motor.setRpm(1'000.0);
        motor.goToStep(100'000'000);
        waitForStep(8'000);
        gpio.takeStepGaps();
        motor.setRpm(100.0); // A period of 600µs
        waitForStep(motor.getCurrentStep() + 8'000);
        stop();
        const auto gaps = gpio.takeStepGaps();
        REQUIRE(gaps.back() >= 600);
        REQUIRE(gaps.back() < 620);
        // Down to the ramp's start (150µs) a little at a time, then to it
        for (std::size_t n = 1; n < gaps.size() && gaps[n] < 600; ++n) {
            INFO("step " << n + 1);
            REQUIRE(gaps[n] < 160);
            REQUIRE(gaps[n] <= gaps[n - 1] + 5);
        }
        REQUIRE(std::count_if(gaps.begin(), gaps.end(), [](auto g) { return g < 160; }) > 5'000);
        // Stopped, the next move starts at the speed set
        motor.goToStep(motor.getCurrentStep() + 10);
        waitForMotor(motor);
        for (const auto gap : gpio.takeStepGaps()) {
            REQUIRE(gap >= 600);
        }
    }

    SECTION("Stopped while slowing to a lower speed, the next move starts at that")
    {
        motor.setDecelerationRamping(100.0);
        motor.setRpm(1'000.0);
        motor.goToStep(100'000'000);
        waitForStep(8'000);
        motor.setRpm(100.0);
        stop();
        gpio.takeStepGaps();
        motor.goToStep(motor.getCurrentStep() + 10);
        waitForMotor(motor);
        for (const auto gap : gpio.takeStepGaps()) {
            REQUIRE(gap >= 600);
        }
    }

    SECTION("Without deceleration ramping, a lower speed is used at once")
    {
        motor.setRpm(1'000.0);
        motor.goToStep(100'000'000);
        waitForStep(8'000);
        motor.setRpm(100.0);
        REQUIRE(motor.getDelay() == 300);
        stop();
    }
}

TEST_CASE("Stepper: decelerateToStop() slows down to a stop, without blocking")
{
    StepTimingGpio gpio;
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 1'000.0, 100.0);
    motor.setRpm(1'000.0);

    SECTION("With deceleration ramping, it runs on by the steps it needs to slow down")
    {
        motor.setDecelerationRamping(100.0);
        motor.goToStep(1'000'000);
        // (Until it's at full speed: 6000 steps from the ramp's start)
        while (motor.getCurrentStep() < 10'000) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const long before = motor.getCurrentStep();
        motor.decelerateToStop();
        const long target = motor.getTargetStep();
        // It's still going, slowing down
        REQUIRE(motor.isRunning());
        REQUIRE(motor.isDecelerating());
        // 6000 steps from full speed (600 rpm at 0.1 a step), counted from
        // wherever it had got to by the call
        REQUIRE(target - before >= 6'000);
        REQUIRE(target - before < 6'000 + 2'000);
        // A second request changes nothing
        motor.decelerateToStop();
        REQUIRE(motor.getTargetStep() == target);
        waitForMotor(motor);
        REQUIRE(motor.getCurrentStep() == target);
        REQUIRE(!motor.isDecelerating());
        const auto gaps = gpio.takeStepGaps();
        REQUIRE(gaps.back() >= 148);
        REQUIRE(gaps.back() < 160);
    }

    SECTION("Without it, it's an ordinary stop")
    {
        motor.goToStep(1'000'000);
        while (motor.getCurrentStep() < 10'000) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        motor.decelerateToStop();
        REQUIRE(!motor.isRunning());
        REQUIRE(motor.getCurrentStep() < 1'000'000);
    }
}

TEST_CASE("Stepper: Check motor synchronisation")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor1(gpio, 0, 0, 0, 1'000, 0.01, 10'000.0);
    mgo::StepperMotor motor2(gpio, 0, 0, 0, 1'000, 0.01, 10'000.0);
    motor1.setRpm(500.0);
    motor2.setRpm(500.0);
    REQUIRE(motor2.getPosition() == 0.0);
    motor2.synchroniseOn(&motor1, [](double pos, double) { return pos / 2.0; });
    motor1.setSpeed(1'000.0);
    motor1.goToPosition(2.4);
    motor1.wait();
    motor2.wait();
    REQUIRE(motor2.getPosition() == Approx(1.2));
}

TEST_CASE("Model:   check tapering")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    // The mock config reader just returns whatever you specify
    // as the default return value
    mgo::Model model(gpio, config);
    model.initialise();
    model.changeMode(mgo::Mode::Taper);
    model.setTaperAngle(45.0);
    model.setMotorSpeed(1, 200.0);
    model.goToPosition(1, -0.5);
    REQUIRE(runUntilStopped(model));
    double pos = model.motorPosition(2);
    REQUIRE(pos < -0.495);
    REQUIRE(pos > -0.505);
}

TEST_CASE("Model:   check tapering (small angle)")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    // The mock config reader just returns whatever you specify
    // as the default return value
    mgo::Model model(gpio, config);
    model.initialise();
    model.changeMode(mgo::Mode::Taper);
    model.setTaperAngle(-1.42);
    model.setMotorSpeed(1, 200.0);
    model.goToPosition(1, -0.5);
    REQUIRE(runUntilStopped(model));
    double pos = model.motorPosition(2);
    REQUIRE(pos != 0.0);
}

TEST_CASE("Scale:   Forward and reverse")
{
    mgo::MockGpio gpio(false);
    // Important that we specify two fictitious but distinct pin numbers for the
    // scale object so that phase detection actually happens:
    mgo::LinearScale scale(gpio, 1, 2, 200);
    // The scale class doesn't have any functions to move (obviously)
    // but the mock gpio class has some mock-only commands to fake the motion
    // similar to the mock rotary encoder callbacker
    REQUIRE(scale.getPositionInMm() == 0.0);
    gpio.scaleSetSpeedStepsPerSec(400.0);
    gpio.scaleGoToPositionMm(1.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    // We expect to see a non-zero value. The value returned is timing dependent so
    // we just expect it to be greater than it was before.
    double mm = scale.getPositionInMm();
    REQUIRE(mm > 0.0);
    // Now reverse:
    gpio.scaleGoToPositionMm(0.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    REQUIRE(scale.getPositionInMm() < mm);
}

TEST_CASE("Scale:   a reversed mock scale counts down as the position goes up")
{
    // (So a config for a lathe whose scale is fitted the other way round,
    // with Axis1ScaleReversed, works in the fake build too)
    mgo::MockGpioOptions options;
    options.linearScaleAxis1Reversed = true;
    mgo::MockGpio gpio(false, options);
    mgo::LinearScale scale(gpio, 1, 2, 200);
    gpio.scaleSetSpeedStepsPerSec(400.0);
    gpio.scaleGoToPositionMm(1.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    REQUIRE(scale.getPositionInMm() < 0.0);
}

TEST_CASE("Scale:   Zeroing")
{
    mgo::MockGpio gpio(false);
    // Important that we specify two fictitious but distinct pin numbers for the
    // scale object so that phase detection actually happens:
    mgo::LinearScale scale(gpio, 1, 2, 200);
    // The scale class doesn't have any functions to move (obvioulsy)
    // but the mock gpio class has some mock-only commands to fake the motion
    // similar to the mock rotary encoder callbacker
    REQUIRE(scale.getPositionInMm() == 0.0);
    gpio.scaleSetSpeedStepsPerSec(400.0);
    gpio.scaleGoToPositionMm(1.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    double mm = scale.getPositionInMm();
    REQUIRE(mm != 0.0);
    scale.setZeroMm();
    REQUIRE(scale.getPositionInMm() == 0.0);
    gpio.scaleGoToPositionMm(0.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    double newMm = scale.getPositionInMm();
    REQUIRE(newMm < 0.0);
}

TEST_CASE("Scale:   Sync with motor")
{
    mgo::MockGpio gpio(false);
    // Note motor's conversion factor is 0.01, so 100 steps is 1.0mm
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 0.01, 10'000.0, 0.1, true, 200);
    mgo::LinearScale scale(gpio, 1, 2, 200);
    motor.setRpm(500.0);
    REQUIRE(scale.getPositionInMm() == 0.0);
    motor.goToStep(100);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 100);
    // Small wait just to let the mock linear scale move
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    double mm = scale.getPositionInMm();
    REQUIRE(mm > 0.0);
    motor.goToStep(50); // This is a reverse now
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 50);
    // Small wait just to let the mock linear scale move
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    mm = scale.getPositionInMm();
    REQUIRE(std::abs(mm - 0.5) < 0.1);
}

TEST_CASE("Scale:   Dithering across an edge doesn't drift")
{
    FakeTickGpio gpio(0);
    mgo::LinearScale scale(gpio, 1, 2, 200);
    // First edge only establishes the phase, so no movement is counted
    scale.callback(2, 1, 0);
    REQUIRE(scale.getPositionInMm() == 0.f);
    // Pin A dithering back and forth (pin B steady). Consecutive edges are on
    // the same pin, and each pair should cancel out.
    for (int i = 0; i < 10; ++i) {
        scale.callback(1, 1, 0);
        REQUIRE(scale.getPositionInMm() == -1.f / 200.f);
        scale.callback(1, 0, 0);
        REQUIRE(scale.getPositionInMm() == 0.f);
    }
    // A callback that doesn't change the level is ignored
    scale.callback(1, 0, 0);
    REQUIRE(scale.getPositionInMm() == 0.f);
}

TEST_CASE("Scale:   Full cycle forwards then backwards")
{
    FakeTickGpio gpio(0);
    mgo::LinearScale scale(gpio, 1, 2, 200);
    // (Each edge has its own tick: a real scale never changes both pins in
    // the same sample)
    scale.callback(2, 1, 0); // establish phase (A low, B high)
    // One full quadrature cycle in one direction: four steps
    scale.callback(1, 1, 10);
    scale.callback(2, 0, 20);
    scale.callback(1, 0, 30);
    scale.callback(2, 1, 40);
    REQUIRE(scale.getPositionInMm() == -4.f / 200.f);
    // The same cycle in the opposite direction brings us back to zero
    scale.callback(2, 0, 50);
    scale.callback(1, 1, 60);
    scale.callback(2, 1, 70);
    scale.callback(1, 0, 80);
    REQUIRE(scale.getPositionInMm() == 0.f);
    REQUIRE(scale.noiseEvents() == 0);
}

TEST_CASE("Scale:   A spike on both pins at once doesn't drift")
{
    // Interference on the lathe made the reading drift steadily with the
    // carriage still: pigpio reports both pins changing in one sample as two
    // callbacks with the same tick, which were counted as steps the same way
    // when the spike began and again when it ended
    for (const int a : { 0, 1 }) {
        for (const int b : { 0, 1 }) {
            CAPTURE(a, b);
            FakeTickGpio gpio(0);
            mgo::LinearScale scale(gpio, 1, 2, 200);
            uint32_t tick = 0;
            // Establish the phase (the first edge only does that), then come
            // to rest at A = a, B = b with real steps (a callback which
            // doesn't change its pin's level is ignored)
            scale.callback(1, 1, tick += 10);
            scale.callback(1, 0, tick += 10);
            scale.callback(1, a, tick += 10);
            scale.callback(2, b, tick += 10);
            const float atRest = scale.getPositionInMm();
            for (int i = 0; i < 10; ++i) {
                tick += 1000;
                scale.callback(1, 1 - a, tick);
                scale.callback(2, 1 - b, tick);
                tick += 3;
                scale.callback(1, a, tick);
                scale.callback(2, b, tick);
                REQUIRE(scale.getPositionInMm() == atRest);
            }
            REQUIRE(scale.noiseEvents() == 20);
            // A real step afterwards still counts
            scale.callback(1, 1 - a, tick += 1000);
            REQUIRE(scale.getPositionInMm() != atRest);
            REQUIRE(scale.noiseEvents() == 20);
        }
    }
}

TEST_CASE("Scale:   DRO stream parsing")
{
    mgo::DroStreamParser parser;
    std::vector<mgo::DroStreamParser::Reading> readings;
    const auto feed = [&](std::string_view text) {
        for (char c : text) {
            if (const auto r = parser.feed(c)) {
                readings.push_back(*r);
            }
        }
    };
    SECTION("Axes, signs and large counts")
    {
        feed("X250383;Y-553984;Z0;");
        REQUIRE(readings.size() == 3);
        REQUIRE(readings[0].axis == 'X');
        REQUIRE(readings[0].counts == 250'383);
        REQUIRE(readings[1].axis == 'Y');
        REQUIRE(readings[1].counts == -553'984);
        REQUIRE(readings[2].axis == 'Z');
        REQUIRE(readings[2].counts == 0);
    }
    SECTION("A token cut short at the start of the stream is skipped")
    {
        feed("83;Y-5;");
        REQUIRE(readings.size() == 1);
        REQUIRE(readings[0].axis == 'Y');
        REQUIRE(readings[0].counts == -5);
    }
    SECTION("Tokens it doesn't understand are skipped")
    {
        // (A tachometer's reading, a letter with no number, a misplaced
        // minus sign and a stray line break)
        feed("T123/45/6;X;Y1-2;Z-;\r\nZ7;X12\n3;X4;");
        REQUIRE(readings.size() == 2);
        REQUIRE(readings[0].axis == 'Z');
        REQUIRE(readings[0].counts == 7);
        REQUIRE(readings[1].axis == 'X');
        REQUIRE(readings[1].counts == 4);
    }
    SECTION("A letter starts a new token, even mid-token")
    {
        feed("X12Y34;");
        REQUIRE(readings.size() == 1);
        REQUIRE(readings[0].axis == 'Y');
        REQUIRE(readings[0].counts == 34);
    }
    SECTION("Too many digits is skipped, not overflowed")
    {
        feed("X1234567890;X1;");
        REQUIRE(readings.size() == 1);
        REQUIRE(readings[0].counts == 1);
    }
}

TEST_CASE("Scale:   A DRO reader with no port has no readings")
{
    mgo::DroSerialReader reader("/dev/no-such-port");
    REQUIRE(!reader.latest('X'));
    REQUIRE(!reader.latest('?'));
}

namespace {

// A scale whose reading the test sets
class SettableScale final : public mgo::IScale {
public:
    std::optional<int32_t> readCounts() const override
    {
        return *m_counts;
    }
    // (Shared, as the AxisScale owns the scale)
    std::shared_ptr<std::optional<int32_t>> m_counts
        = std::make_shared<std::optional<int32_t>>(1'000);
};

mgo::AxisScale::Settings axisScaleSettings(bool reversed = false, double faultMm = 0.0)
{
    return { .axisLabel = "X",
             .countsPerMm = 100.0,
             .reversed = reversed,
             .settleTime = std::chrono::milliseconds(500),
             .maxSettleTime = std::chrono::milliseconds(3'000),
             .faultMm = faultMm };
}

struct AxisScaleTest {
    explicit AxisScaleTest(bool reversed = false, double faultMm = 0.0)
        : AxisScaleTest(axisScaleSettings(reversed, faultMm))
    {
    }
    explicit AxisScaleTest(mgo::AxisScale::Settings settings)
    {
        auto scale = std::make_unique<SettableScale>();
        counts = scale->m_counts;
        axisScale = std::make_unique<mgo::AxisScale>(std::move(scale), std::move(settings));
    }
    // Advances the clock, then updates the scale with the motor at motorMm
    void update(double motorMm, bool running, int afterMs = 50)
    {
        now += std::chrono::milliseconds(afterMs);
        axisScale->update(motorMm, running, speed, now);
    }
    // The motor's speed (mm/min), as given to the scale
    double speed { 100.0 };
    // Updates every 50ms for a while, with the motor stopped at motorMm
    void rest(double motorMm, int forMs)
    {
        for (int t = 0; t < forMs; t += 50) {
            update(motorMm, false);
        }
    }
    std::shared_ptr<std::optional<int32_t>> counts;
    std::unique_ptr<mgo::AxisScale> axisScale;
    mgo::AxisScale::Clock::time_point now {};
};

} // namespace

TEST_CASE("Scale:   An axis's scale is lined up with its motor once settled")
{
    AxisScaleTest t;
    REQUIRE(t.axisScale->hasReading());
    REQUIRE(!t.axisScale->isAligned());
    REQUIRE(!t.axisScale->positionMm());
    // Not lined up before the reading has been steady for the settle time
    t.rest(2.0, 400);
    REQUIRE(!t.axisScale->isAligned());
    t.rest(2.0, 200);
    REQUIRE(t.axisScale->isAligned());
    REQUIRE(*t.axisScale->positionMm() == Approx(2.0));
    REQUIRE(*t.axisScale->differenceMm(2.0) == Approx(0.0));

    // The motor moves 1mm, and so does the scale: no difference
    t.update(2.5, true);
    *t.counts = 1'100;
    t.rest(3.0, 1'000);
    REQUIRE(*t.axisScale->positionMm() == Approx(3.0));
    REQUIRE(*t.axisScale->differenceMm(3.0) == Approx(0.0));

    // It moves another 1mm, but the scale only 0.9mm (lost steps)
    t.update(3.5, true);
    *t.counts = 1'190;
    t.rest(4.0, 1'000);
    REQUIRE(*t.axisScale->differenceMm(4.0) == Approx(-0.1));
}

namespace {

// A sender which, like the mill's, averages its readings over the last second
// (20 of them, at one every 50ms), following a table at tableMm
struct AveragingSender {
    int32_t counts(double tableMm)
    {
        recent.push_back(tableMm);
        if (recent.size() > 20) {
            recent.pop_front();
        }
        double total = 0.0;
        for (const double mm : recent) {
            total += mm;
        }
        return 1'000 + static_cast<int32_t>(std::lround(total / recent.size() * 100.0));
    }
    std::deque<double> recent;
};

} // namespace

TEST_CASE("Scale:   A stall while moving is seen at once, allowing for the scale's lag")
{
    auto settings = axisScaleSettings();
    settings.lag = std::chrono::milliseconds(1'000);
    settings.stallMm = 1.0;
    AxisScaleTest t(settings);
    t.speed = 600.0; // (0.5mm every 50ms)
    AveragingSender sender;
    // Lined up at 0
    for (int n = 0; n < 20; ++n) {
        *t.counts = sender.counts(0.0);
        t.update(0.0, false);
    }
    REQUIRE(t.axisScale->isAligned());
    // Two seconds' move at 600mm/min, the table keeping up: the reading lags
    // by several mm, but that's allowed for
    double motor = 0.0;
    for (int n = 0; n < 40; ++n) {
        motor += 0.5;
        *t.counts = sender.counts(motor);
        t.update(motor, true);
    }
    REQUIRE(*t.axisScale->positionMm() < motor - 2.0);
    REQUIRE(!t.axisScale->stallMm());
    // Then the table stops, while the motor carries on. Through the
    // sender's averaging, the reading falls behind by 5t² mm after t
    // seconds at this speed, so it's seen within half a second (and 1mm
    // further on is 0.45s, so not much before)
    const double table = motor;
    for (int n = 0; n < 8; ++n) {
        motor += 0.5;
        *t.counts = sender.counts(table);
        t.update(motor, true);
    }
    REQUIRE(!t.axisScale->stallMm());
    for (int n = 0; n < 2 && !t.axisScale->stallMm(); ++n) {
        motor += 0.5;
        *t.counts = sender.counts(table);
        t.update(motor, true);
    }
    REQUIRE(t.axisScale->stallMm());
    REQUIRE(*t.axisScale->stallMm() > 1.0);
    // It stays until the next move starts, which (once the reading has
    // settled, and the motor's position is set from it) is a fresh start
    for (int n = 0; n < 30; ++n) {
        *t.counts = sender.counts(table);
        t.update(motor, false);
    }
    REQUIRE(t.axisScale->stallMm());
    t.axisScale->motorRebased(table);
    *t.counts = sender.counts(table + 0.5);
    t.update(table + 0.5, true);
    REQUIRE(!t.axisScale->stallMm());
}

TEST_CASE("Scale:   Moving back the other way isn't a stall")
{
    auto settings = axisScaleSettings();
    settings.lag = std::chrono::milliseconds(1'000);
    settings.stallMm = 1.0;
    settings.movingFaultMm = 1.0;
    AxisScaleTest t(settings);
    t.speed = 600.0;
    AveragingSender sender;
    for (int n = 0; n < 20; ++n) {
        *t.counts = sender.counts(0.0);
        t.update(0.0, false);
    }
    // Out 10mm, then straight back, and out again, the table keeping up
    double motor = 0.0;
    for (const double step : { 0.5, -0.5, 0.5 }) {
        for (int n = 0; n < 20; ++n) {
            motor += step;
            *t.counts = sender.counts(motor);
            t.update(motor, true);
        }
    }
    REQUIRE(!t.axisScale->stallMm());
    REQUIRE(!t.axisScale->misreadJumpMm());
}

TEST_CASE("Scale:   A reading which jumps, or gets ahead of the motor, while moving is a misread")
{
    auto settings = axisScaleSettings();
    settings.movingFaultMm = 1.0;
    AxisScaleTest t(settings);
    t.speed = 600.0;
    t.rest(0.0, 600);
    REQUIRE(t.axisScale->isAligned());
    double motor = 0.0;
    SECTION("A jump")
    {
        for (int n = 0; n < 4; ++n) {
            motor += 0.5;
            *t.counts = 1'000 + static_cast<int32_t>(std::lround(motor * 100.0));
            t.update(motor, true);
        }
        REQUIRE(!t.axisScale->misreadJumpMm());
        // (0.5mm is as far as the table can go in 50ms; this is 2.5mm)
        **t.counts += 250;
        t.update(motor, true);
        REQUIRE(t.axisScale->misreadJumpMm());
        REQUIRE(*t.axisScale->misreadJumpMm() == Approx(2.5));
    }
    SECTION("Creeping ahead")
    {
        // Each step a little further than the motor's
        for (int n = 0; n < 10 && !t.axisScale->misreadJumpMm(); ++n) {
            motor += 0.5;
            *t.counts = 1'000 + static_cast<int32_t>(std::lround(motor * 130.0));
            t.update(motor, true);
        }
        REQUIRE(t.axisScale->misreadJumpMm());
        REQUIRE(*t.axisScale->misreadJumpMm() > 1.0);
        REQUIRE(!t.axisScale->stallMm());
    }
}

TEST_CASE("Scale:   A reversed scale counts the other way")
{
    AxisScaleTest t(true);
    t.rest(0.0, 600);
    REQUIRE(t.axisScale->isAligned());
    *t.counts = 900;
    REQUIRE(*t.axisScale->positionMm() == Approx(1.0));
}

TEST_CASE("Scale:   A reading which keeps changing settles after the longest time")
{
    AxisScaleTest t;
    for (int ms = 0; ms < 2'900; ms += 100) {
        *t.counts = 1'000 + (ms / 100) % 2;
        t.update(0.0, false, 100);
    }
    REQUIRE(!t.axisScale->isAligned());
    t.update(0.0, false, 200);
    REQUIRE(t.axisScale->isAligned());
}

TEST_CASE("Scale:   Realigning, e.g. after zeroing")
{
    AxisScaleTest t;
    t.rest(5.0, 600);
    REQUIRE(*t.axisScale->positionMm() == Approx(5.0));
    // The axis is zeroed where it is: at rest, so lined up again at once
    t.axisScale->realign();
    REQUIRE(!t.axisScale->positionMm());
    t.update(0.0, false);
    REQUIRE(*t.axisScale->positionMm() == Approx(0.0));
}

TEST_CASE("Scale:   Losing the readings means lining up again")
{
    AxisScaleTest t;
    t.rest(1.0, 600);
    REQUIRE(t.axisScale->isAligned());
    // The sender is switched off and on: its count starts again from
    // wherever the scale is
    *t.counts = std::nullopt;
    t.update(1.0, false);
    REQUIRE(!t.axisScale->hasReading());
    REQUIRE(!t.axisScale->isAligned());
    REQUIRE(!t.axisScale->positionMm());
    *t.counts = 0;
    t.rest(1.0, 600);
    REQUIRE(*t.axisScale->positionMm() == Approx(1.0));
}

TEST_CASE("Scale:   Not lined up while the motor is moving")
{
    AxisScaleTest t;
    for (int i = 0; i < 40; ++i) {
        t.update(i * 0.1, true);
    }
    REQUIRE(!t.axisScale->isAligned());
    t.rest(4.0, 600);
    REQUIRE(t.axisScale->isAligned());
}

TEST_CASE("Scale:   A move between two updates is still a move, and settles")
{
    AxisScaleTest t;
    t.rest(0.0, 600);
    REQUIRE(t.axisScale->isAligned());
    const int settles = t.axisScale->settleCount();
    // The motor moved 1mm without ever being seen running
    *t.counts = 1'100;
    t.update(1.0, false);
    REQUIRE(t.axisScale->settleCount() == settles);
    t.rest(1.0, 600);
    REQUIRE(t.axisScale->settleCount() == settles + 1);
    REQUIRE(*t.axisScale->differenceMm(1.0) == Approx(0.0));
    // Zeroing (a realign) isn't a move: lined up again at once
    t.axisScale->realign();
    t.update(0.0, false);
    REQUIRE(t.axisScale->isAligned());
    REQUIRE(t.axisScale->settleCount() == settles + 1);
}

TEST_CASE("Scale:   At rest, a change of more than a count settles again")
{
    AxisScaleTest t;
    t.rest(0.0, 600);
    REQUIRE(t.axisScale->isAligned());
    const int settles = t.axisScale->settleCount();
    // A count of flicker, either way, is ignored
    for (int n = 0; n < 10; ++n) {
        *t.counts = 1'000 + (n % 2 == 0 ? 1 : -1);
        t.update(0.0, false, 300);
    }
    REQUIRE(t.axisScale->settleCount() == settles);
    // Drifting a count, then another: two counts from where it settled
    *t.counts = 1'001;
    t.rest(0.0, 600);
    REQUIRE(t.axisScale->settleCount() == settles);
    *t.counts = 1'002;
    t.update(0.0, false);
    REQUIRE(t.axisScale->settleCount() == settles); // (settling)
    t.rest(0.0, 600);
    REQUIRE(t.axisScale->settleCount() == settles + 1);
    REQUIRE(*t.axisScale->positionMm() == Approx(0.02));
    // Measured from there now: a count more is flicker again
    *t.counts = 1'003;
    t.rest(0.0, 600);
    REQUIRE(t.axisScale->settleCount() == settles + 1);
}

TEST_CASE("Scale:   A reading which only flickers is steady once settled; one which jumps isn't")
{
    AxisScaleTest t;
    t.rest(0.0, 600);
    REQUIRE(t.axisScale->isSteady());
    // Changed at rest: not steady while settling
    *t.counts = 1'005;
    t.update(0.0, false);
    REQUIRE(!t.axisScale->isSteady());
    // Flickering by a count until the longest time: still steady (it does
    // that for ever on the mill)
    for (int ms = 0; ms < 3'000; ms += 100) {
        *t.counts = 1'005 + (ms / 100) % 2;
        t.update(0.0, false, 100);
    }
    REQUIRE(t.axisScale->isSteady());
    // Jumping about until the longest time: settles, but isn't steady
    const int settles = t.axisScale->settleCount();
    for (int n = 0; n < 40 && t.axisScale->settleCount() == settles; ++n) {
        *t.counts = 1'005 + 50 * (n % 2);
        t.update(0.0, false, 100);
    }
    REQUIRE(t.axisScale->settleCount() == settles + 1);
    REQUIRE(!t.axisScale->isSteady());
    // Once it settles properly again, it's steady
    *t.counts = 1'020;
    t.rest(0.0, 600);
    REQUIRE(t.axisScale->settleCount() == settles + 2);
    REQUIRE(t.axisScale->isSteady());
}

TEST_CASE("Scale:   A reading which settled jumping about is steady once it stays put")
{
    // (On the mill, Dec 2026: a reading settled still jumping about, then
    // stayed put. It stayed unsteady, and a mismatch answered with Y waited
    // for it to settle again for ever, as nothing could move meanwhile)
    AxisScaleTest t;
    t.rest(0.0, 600);
    REQUIRE(t.axisScale->isSteady());
    const int settles = t.axisScale->settleCount();
    for (int n = 0; n < 40 && t.axisScale->settleCount() == settles; ++n) {
        *t.counts = 1'005 + 50 * (n % 2);
        t.update(0.0, false, 100);
    }
    REQUIRE(t.axisScale->settleCount() == settles + 1);
    REQUIRE(!t.axisScale->isSteady());
    // Then it stays where it settled, flickering by a count: not steady until
    // it has done that for the settle time, and without settling again
    const int32_t settled = **t.counts;
    for (int ms = 0; ms < 400; ms += 50) {
        *t.counts = settled + (ms / 50) % 2;
        t.update(0.0, false);
        REQUIRE(!t.axisScale->isSteady());
    }
    t.rest(0.0, 200);
    REQUIRE(t.axisScale->isSteady());
    REQUIRE(t.axisScale->settleCount() == settles + 1);
}

TEST_CASE("Scale:   A jump at rest bigger than the fault limit is a misread")
{
    AxisScaleTest t(false, 5.0);
    t.rest(0.0, 600);
    // Up to the limit, the table could have moved (e.g. knocked)
    *t.counts = 1'400;
    t.rest(0.0, 600);
    REQUIRE(!t.axisScale->misreadJumpMm());
    // Further, it can't have: seen at once, not when it settles
    *t.counts = 2'000;
    t.update(0.0, false);
    REQUIRE(t.axisScale->misreadJumpMm());
    REQUIRE(*t.axisScale->misreadJumpMm() == Approx(6.0));
    // It stays (the first jump) until the scale is lined up again
    *t.counts = -50'000;
    t.rest(0.0, 600);
    REQUIRE(*t.axisScale->misreadJumpMm() == Approx(6.0));
    t.axisScale->realign();
    REQUIRE(!t.axisScale->misreadJumpMm());
    t.rest(0.0, 600);
    REQUIRE(t.axisScale->isAligned());
    REQUIRE(*t.axisScale->positionMm() == Approx(0.0));

    // A move can go any distance
    t.update(50.0, true);
    *t.counts = -45'000;
    t.rest(50.0, 1'000);
    REQUIRE(!t.axisScale->misreadJumpMm());
    // Off unless set
    AxisScaleTest off;
    off.rest(0.0, 600);
    *off.counts = 100'000;
    off.rest(0.0, 600);
    REQUIRE(!off.axisScale->misreadJumpMm());
}

namespace {

// A manual axis (1 count = 0.01mm) on a scale whose reading the test sets
struct ManualAxisTest {
    explicit ManualAxisTest(bool reversed = false)
    {
        auto scale = std::make_unique<SettableScale>();
        counts = scale->m_counts;
        axis = std::make_unique<mgo::ManualAxis>(
            std::move(scale),
            mgo::ManualAxis::Settings { .label = "Y", .countsPerMm = 100.0, .reversed = reversed });
    }
    std::shared_ptr<std::optional<int32_t>> counts;
    std::unique_ptr<mgo::ManualAxis> axis;
};

} // namespace

TEST_CASE("Manual axis: starts at zero")
{
    ManualAxisTest t;
    REQUIRE(t.axis->hasReading());
    REQUIRE(*t.axis->positionMm() == Approx(0.0));
    *t.counts = 1'250;
    REQUIRE(*t.axis->positionMm() == Approx(2.5));
}

TEST_CASE("Manual axis: with no reading at first, starts at zero once there is one")
{
    auto scale = std::make_unique<SettableScale>();
    auto counts = scale->m_counts;
    *counts = std::nullopt;
    mgo::ManualAxis axis(std::move(scale), mgo::ManualAxis::Settings { .label = "Y" });
    REQUIRE(!axis.positionMm());
    *counts = 5'000;
    axis.update();
    REQUIRE(*axis.positionMm() == Approx(0.0));
}

TEST_CASE("Manual axis: zero, set and half")
{
    ManualAxisTest t;
    // Moved by hand, and zeroed there
    *t.counts = 2'000;
    REQUIRE(*t.axis->positionMm() == Approx(10.0));
    *t.counts = 1'000;
    REQUIRE(t.axis->zero());
    REQUIRE(*t.axis->positionMm() == Approx(0.0));
    *t.counts = 1'500;
    REQUIRE(*t.axis->positionMm() == Approx(5.0));

    SECTION("Half: zero is then halfway between the two edges")
    {
        REQUIRE(t.axis->half());
        REQUIRE(*t.axis->positionMm() == Approx(2.5));
        *t.counts = 1'250;
        REQUIRE(*t.axis->positionMm() == Approx(0.0));
    }
    SECTION("Set")
    {
        REQUIRE(t.axis->setPositionMm(-3.0));
        REQUIRE(*t.axis->positionMm() == Approx(-3.0));
        *t.counts = 1'600;
        REQUIRE(*t.axis->positionMm() == Approx(-2.0));
    }
}

TEST_CASE("Manual axis: a reversed scale counts the other way")
{
    ManualAxisTest t(true);
    *t.counts = 900;
    REQUIRE(*t.axis->positionMm() == Approx(1.0));
}

TEST_CASE("Manual axis: losing the readings loses the zero; it starts at zero again")
{
    ManualAxisTest t;
    REQUIRE(t.axis->setPositionMm(4.0));
    *t.counts = std::nullopt;
    t.axis->update();
    REQUIRE(!t.axis->hasReading());
    REQUIRE(!t.axis->positionMm());
    // Nothing to zero, set or halve from
    REQUIRE(!t.axis->zero());
    REQUIRE(!t.axis->setPositionMm(1.0));
    REQUIRE(!t.axis->half());
    // (e.g. the sender was switched off and on again, so its count started
    // again: the old offset would put the zero anywhere)
    *t.counts = 0;
    t.axis->update();
    REQUIRE(*t.axis->positionMm() == Approx(0.0));
}

TEST_CASE("Backlash: the moves, and the arithmetic")
{
    // From 10, moving 1mm right first, with 0.4mm of compensation
    mgo::BacklashMeasurement m(10.0, 1.0, 1, 0.4);
    const std::vector<double> targets { 11.0, 10.0, 11.0, 10.0, 11.0, 10.0 };
    // The table falls short by 0.05 on each reversal (so the real backlash is
    // 0.45); on the first move it's already taken up. The scale reads the
    // table, which starts at 3 (the scale's own frame doesn't matter)
    double table = 3.0;
    for (std::size_t n = 0; n < targets.size(); ++n) {
        REQUIRE(!m.finished());
        REQUIRE(m.movesDone() == static_cast<int>(n));
        REQUIRE(*m.nextTarget() == Approx(targets[n]));
        const double move = n == 0 ? 1.0 : (n % 2 == 0 ? 0.95 : -0.95);
        table += move;
        m.record(targets[n], table);
    }
    REQUIRE(m.finished());
    REQUIRE(!m.nextTarget());
    const auto r = m.result();
    REQUIRE(r.positiveShortfallMm == Approx(0.05));
    REQUIRE(r.negativeShortfallMm == Approx(0.05));
    REQUIRE(r.spreadMm == Approx(0.0).margin(1e-9));
    REQUIRE(r.backlashMm() == Approx(0.45));
}

TEST_CASE("Backlash: too much compensation, measured to the left first")
{
    // The table goes 0.02 too far on each reversal: the backlash is 0.38
    mgo::BacklashMeasurement m(0.0, 1.0, -1, 0.4);
    REQUIRE(*m.nextTarget() == Approx(-1.0));
    double table = 0.0;
    const std::vector<double> moves { -1.0, 1.02, -1.02, 1.03, -1.01, 1.02 };
    for (double move : moves) {
        const double target = *m.nextTarget();
        table += move;
        m.record(target, table);
    }
    const auto r = m.result();
    REQUIRE(r.positiveShortfallMm == Approx(-(0.02 + 0.03 + 0.02) / 3.0));
    REQUIRE(r.negativeShortfallMm == Approx(-(0.02 + 0.01) / 2.0));
    REQUIRE(r.spreadMm == Approx(0.02));
    REQUIRE(r.backlashMm() == Approx(0.4 + (r.positiveShortfallMm + r.negativeShortfallMm) / 2.0));
}

TEST_CASE("Backlash: a survey along the axis")
{
    mgo::BacklashSurvey survey;
    REQUIRE(survey.empty());
    // Each measured with 0.4 of compensation: the backlash is that plus the
    // shortfall
    const auto measured = [](double shortfall) {
        mgo::BacklashMeasurement::Result r;
        r.compensationMm = 0.4;
        r.positiveShortfallMm = shortfall;
        r.negativeShortfallMm = shortfall;
        return r;
    };
    survey.add(-50.0, measured(-0.09)); // 0.31
    REQUIRE(survey.meanMm() == Approx(0.31));
    REQUIRE(survey.smallestMm() == Approx(0.31));
    REQUIRE(survey.largestMm() == Approx(0.31));
    survey.add(0.0, measured(0.05)); // 0.45
    survey.add(50.0, measured(0.0)); // 0.40
    REQUIRE(!survey.empty());
    REQUIRE(survey.positions().size() == 3);
    REQUIRE(survey.positions()[1].atMm == Approx(0.0));
    REQUIRE(survey.positions()[1].result.backlashMm() == Approx(0.45));
    REQUIRE(survey.meanMm() == Approx((0.31 + 0.45 + 0.40) / 3.0));
    REQUIRE(survey.smallestMm() == Approx(0.31));
    REQUIRE(survey.largestMm() == Approx(0.45));
    survey.discardLast();
    REQUIRE(survey.positions().size() == 2);
    REQUIRE(survey.meanMm() == Approx(0.38));
    survey.discardLast();
    survey.discardLast();
    REQUIRE(survey.empty());
    survey.discardLast(); // (nothing to discard)
    REQUIRE(survey.empty());
}

TEST_CASE("Config: changing a value leaves the rest of the file as it was")
{
    const std::string text = "# A note about X\n"
                             "Axis1StepsPerRev = 4000\n"
                             "#Axis1BacklashCompensationSteps = 1\n"
                             "  axis1backlashcompensationsteps   =   820\n"
                             "Axis1BacklashTakeUpSpeed = 100\n";
    const std::string key = "Axis1BacklashCompensationSteps";
    std::string error;

    // (Matched as the reader matches it: case ignored, and not commented out)
    auto changed = mgo::replaceConfigValue(text, key, "1446", "", error);
    REQUIRE(changed);
    REQUIRE(
        *changed
        == "# A note about X\n"
           "Axis1StepsPerRev = 4000\n"
           "#Axis1BacklashCompensationSteps = 1\n"
           "  axis1backlashcompensationsteps   =   1446\n"
           "Axis1BacklashTakeUpSpeed = 100\n");

    // A comment goes above it, and a later change replaces it
    changed = mgo::replaceConfigValue(text, key, "1446", "14 Dec 2026, measured", error);
    REQUIRE(changed);
    REQUIRE(
        *changed
        == "# A note about X\n"
           "Axis1StepsPerRev = 4000\n"
           "#Axis1BacklashCompensationSteps = 1\n"
           "# Axis1BacklashCompensationSteps: 14 Dec 2026, measured\n"
           "  axis1backlashcompensationsteps   =   1446\n"
           "Axis1BacklashTakeUpSpeed = 100\n");
    changed = mgo::replaceConfigValue(*changed, key, "1300", "15 Dec 2026, again", error);
    REQUIRE(changed);
    REQUIRE(
        *changed
        == "# A note about X\n"
           "Axis1StepsPerRev = 4000\n"
           "#Axis1BacklashCompensationSteps = 1\n"
           "# Axis1BacklashCompensationSteps: 15 Dec 2026, again\n"
           "  axis1backlashcompensationsteps   =   1300\n"
           "Axis1BacklashTakeUpSpeed = 100\n");

    // Windows line endings, no spaces, and no ending on the last line
    changed = mgo::replaceConfigValue("A=1\r\nB=2", "b", "3", "note", error);
    REQUIRE(changed);
    REQUIRE(*changed == "A=1\r\n# b: note\nB=3");
    changed = mgo::replaceConfigValue("A=1\r\nB=2\r\n", "B", "3", "note", error);
    REQUIRE(changed);
    REQUIRE(*changed == "A=1\r\n# B: note\r\nB=3\r\n");
    // An empty value
    changed = mgo::replaceConfigValue("A =\n", "A", "5", "", error);
    REQUIRE(changed);
    REQUIRE(*changed == "A = 5\n");

    // Not set, or set twice: nothing is changed
    REQUIRE(
        !mgo::replaceConfigValue("# Axis1BacklashCompensationSteps = 1\n", key, "2", "", error));
    REQUIRE(error == "Axis1BacklashCompensationSteps isn't set in it");
    REQUIRE(!mgo::replaceConfigValue("A = 1\nB = 2\na = 3\n", "A", "4", "", error));
    REQUIRE(error == "A is set more than once");
}

TEST_CASE("Config: a value changed in the file, and for the rest of the run")
{
    const auto dir = std::filesystem::temp_directory_path() / "lc_test_config_update";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "lc.cfg").string();
    const std::string original = "# The lathe\nAxis1BacklashCompensationSteps = 500\nOther = x\n";
    {
        std::ofstream out(path);
        out << original;
    }
    const auto contents = [](const std::string& file) {
        std::ifstream in(file);
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    };
    mgo::ConfigReader config(path);
    REQUIRE(config.fileName() == path);
    REQUIRE(config.readLong("Axis1BacklashCompensationSteps", 0) == 500);

    REQUIRE(!mgo::updateConfigFile(path, "Axis1BacklashCompensationSteps", "620", "measured"));
    REQUIRE(
        contents(path)
        == "# The lathe\n# Axis1BacklashCompensationSteps: measured\n"
           "Axis1BacklashCompensationSteps = 620\nOther = x\n");
    REQUIRE(contents(path + ".bak") == original);
    REQUIRE(!std::filesystem::exists(path + ".new"));
    REQUIRE(mgo::ConfigReader(path).readLong("Axis1BacklashCompensationSteps", 0) == 620);
    // (The reader already open still has the old value, cached, until set)
    REQUIRE(config.readLong("Axis1BacklashCompensationSteps", 0) == 500);
    config.set("Axis1BacklashCompensationSteps", "620");
    REQUIRE(config.readLong("Axis1BacklashCompensationSteps", 0) == 620);
    REQUIRE(config.readLong("axis1backlashcompensationsteps", 0) == 620);
    REQUIRE(config.read("Other") == "x");

    // A key it doesn't set: the file is left alone
    const auto failed = mgo::updateConfigFile(path, "Missing", "1", "");
    REQUIRE(failed);
    REQUIRE(failed->find("Missing isn't set in it") != std::string::npos);
    REQUIRE(contents(path).find("= 620") != std::string::npos);
    REQUIRE(contents(path + ".bak") == original);
    // Nor a file that isn't there
    REQUIRE(mgo::updateConfigFile((dir / "none.cfg").string(), "A", "1", ""));
    std::filesystem::remove_all(dir);
}

TEST_CASE("Scale:   A simulated table with backlash takes up its slack before moving")
{
    std::atomic<double> position { 0.0 };
    for (const int sign : { 1, -1 }) {
        INFO("slack's sign " << sign);
        position = 0.0;
        // 0.3mm of slack, pushed along as the position goes the slack's way
        mgo::FakeDroScale scale(
            [&position]() { return position.load(); }, 100.0, false, 0.3 * sign);
        REQUIRE(scale.tableMm() == Approx(0.0));
        position = 1.0 * sign;
        REQUIRE(scale.tableMm() == Approx(1.0 * sign));
        // Back the other way: the slack is taken up first
        position = 0.8 * sign;
        REQUIRE(scale.tableMm() == Approx(1.0 * sign));
        position = 0.6 * sign;
        REQUIRE(scale.tableMm() == Approx(0.9 * sign));
        // And forwards again: the slack again, then it's pushed along
        position = 0.8 * sign;
        REQUIRE(scale.tableMm() == Approx(0.9 * sign));
        position = 1.3 * sign;
        REQUIRE(scale.tableMm() == Approx(1.3 * sign));
    }
}

TEST_CASE("Scale:   The simulated DRO scale follows a position")
{
    std::atomic<double> position { 0.0 };
    mgo::FakeDroScale scale([&position]() { return position.load(); }, 100.0, false);
    REQUIRE(*scale.readCounts() == mgo::FakeDroScale::START_COUNTS);
    position = 2.0;
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    REQUIRE(*scale.readCounts() == mgo::FakeDroScale::START_COUNTS + 200);
    scale.setErrorMm(-0.5);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    REQUIRE(*scale.readCounts() == mgo::FakeDroScale::START_COUNTS + 150);
}

TEST_CASE("Encoder: spindle pulses count up, and down when reversed")
{
    FakeTickGpio gpio(1'000'000);
    mgo::RotaryEncoder re(gpio, RE_PIN_A, RE_PIN_B, 2'000, 0.35f);
    REQUIRE(re.getPulsesPerSpindleRev() == 700);
    // (The first pulse ends the warm-up)
    for (uint32_t k = 0; k < 6; ++k) {
        feedEncoderPulse(re, 500'000 + k * 1'000);
    }
    REQUIRE(re.getSpindlePulses() == 5);
    // Reversed: pin A leads pin B. (The first cycle or two may still count
    // forwards, while the direction change is seen)
    const auto reversedPulse = [&re](uint32_t tick) {
        re.callback(RE_PIN_A, 1, tick);
        re.callback(RE_PIN_B, 1, tick + 200);
        re.callback(RE_PIN_A, 0, tick + 400);
        re.callback(RE_PIN_B, 0, tick + 600);
    };
    reversedPulse(510'000);
    reversedPulse(511'000);
    REQUIRE(re.getRotationDirection() == mgo::RotationDirection::reversed);
    const int64_t before = re.getSpindlePulses();
    for (uint32_t k = 0; k < 4; ++k) {
        reversedPulse(512'000 + k * 1'000);
    }
    REQUIRE(re.getSpindlePulses() == before - 4);
}

TEST_CASE("Encoder: spindle position carries on from the last pulse, up to a limit")
{
    // Pulses every 1ms, the last one half a millisecond before "now"
    const uint32_t now = 1'000'000;
    FakeTickGpio gpio(now);
    mgo::RotaryEncoder re(gpio, RE_PIN_A, RE_PIN_B, 2'000, 0.35f);
    for (uint32_t k = 0; k <= 10; ++k) {
        feedEncoderPulse(re, now - 10'500 + k * 1'000);
    }
    REQUIRE(re.getSpindlePulses() == 10);
    // So half a pulse on. (Each getTick() moves the fake clock on by 1µs)
    REQUIRE(re.getSpindlePosition() == Approx(10.5).margin(0.01));
    // ...but no more than the limit's worth, e.g. if the spindle has stopped
    gpio.delayMicroSeconds(100'000);
    const double limit
        = static_cast<double>(mgo::RotaryEncoder::MAX_EXTRAPOLATION_MICROSECONDS) / 1'000.0;
    REQUIRE(re.getSpindlePosition() == Approx(10.0 + limit));
    // A new pulse starts again from there
    feedEncoderPulse(re, gpio.peekTick() - 4'000);
    REQUIRE(re.getSpindlePulses() == 11);
}

TEST_CASE("Encoder: Callbacks stop when encoder is destroyed")
{
    mgo::MockGpio gpio(false);
    {
        mgo::RotaryEncoder re(gpio, 23, 24, 2000, 35.f / 30.f);
        while (re.warmingUp()) {
            gpio.delayMicroSeconds(1'000);
        }
    }
    // The mock's callbacker thread must no longer be calling into the
    // destroyed encoder. (AddressSanitizer will report it if it is.)
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    // ...and we can register a new encoder with the same GPIO object
    mgo::RotaryEncoder re2(gpio, 23, 24, 2000, 35.f / 30.f);
    while (re2.warmingUp()) {
        gpio.delayMicroSeconds(1'000);
    }
    REQUIRE(re2.warmingUp() == false);
}

TEST_CASE("Stepper: Idle motor thread doesn't spin")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 0.01, 1'000.0);
    motor.setRpm(100.0);
    motor.goToStep(10);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 10);
    // While idle, the motor thread should be asleep rather than spinning
    // (previously this used a whole core: ~300ms of CPU time here)
    const std::clock_t start = std::clock();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const double cpuMs = 1'000.0 * static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC;
    REQUIRE(cpuMs < 50.0);
    // ...and must wake up promptly when given something to do
    motor.goToStep(20);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 20);
}

TEST_CASE("Stepper: stop() returns promptly")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 0.01, 1'000.0);
    motor.setRpm(100.0);
    motor.goToStep(1'000'000);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(motor.isRunning());
    const auto start = std::chrono::steady_clock::now();
    motor.stop();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    REQUIRE(!motor.isRunning());
    // Previously stop() always took 50ms
    REQUIRE(elapsed < std::chrono::milliseconds(20));
}

namespace {

mgo::JoystickEvent button(unsigned n, bool pressed, bool initial = false)
{
    return { mgo::JoystickEvent::Type::Button, n, pressed ? 1.f : 0.f, initial };
}

mgo::JoystickEvent axis(mgo::JoystickAxis a, float value, bool initial = false)
{
    return { mgo::JoystickEvent::Type::Axis, static_cast<unsigned>(a), value, initial };
}

using Keys = std::vector<int>;

} // end anonymous namespace

TEST_CASE("Joystick: buttons")
{
    mgo::JoystickKeyMapper m;
    REQUIRE(m.process({ button(0, true) }) == Keys { mgo::key::AltW });
    REQUIRE(m.process({ button(0, false) }).empty()); // release does nothing
    REQUIRE(m.process({ button(5, true), button(5, false) }) == Keys { mgo::key::SPACE });
    REQUIRE(m.process({ button(8, true) }) == Keys { mgo::key::a1_f });
    // Button 9 is a "shift", so does nothing by itself
    REQUIRE(m.process({ button(9, true) }).empty());
}

TEST_CASE("Joystick: D-pad nudges, with shift")
{
    mgo::JoystickKeyMapper m;
    REQUIRE(m.process({ axis(mgo::JoystickAxis::PovX, 100.f) }) == Keys { mgo::key::d });
    REQUIRE(m.process({ axis(mgo::JoystickAxis::PovX, 0.f) }).empty());
    REQUIRE(m.process({ axis(mgo::JoystickAxis::PovY, -100.f) }) == Keys { mgo::key::w });
    REQUIRE(m.process({ axis(mgo::JoystickAxis::PovY, 0.f) }).empty());
    // With button 9 held, the nudges are the shifted (finer) ones
    REQUIRE(
        m.process({ button(9, true), axis(mgo::JoystickAxis::PovX, -100.f) })
        == Keys { mgo::key::A });
    // Holding the D-pad doesn't repeat by itself: only another joystick event
    // causes the state to be looked at again
    REQUIRE(m.process({}).empty());
}

TEST_CASE("Joystick: left stick moves once per push")
{
    mgo::JoystickKeyMapper m;
    REQUIRE(m.process({ axis(mgo::JoystickAxis::X, 100.f) }) == Keys { mgo::key::js_right });
    // Still held fully over: no repeat
    REQUIRE(m.process({ axis(mgo::JoystickAxis::X, 100.f) }).empty());
    REQUIRE(m.process({ axis(mgo::JoystickAxis::X, 0.f) }).empty());
    REQUIRE(m.process({ axis(mgo::JoystickAxis::X, -100.f) }) == Keys { mgo::key::js_left });
    REQUIRE(m.process({ axis(mgo::JoystickAxis::X, 0.f) }).empty());
    REQUIRE(m.process({ axis(mgo::JoystickAxis::Y, -100.f) }) == Keys { mgo::key::js_up });
    REQUIRE(m.process({ axis(mgo::JoystickAxis::Y, 0.f) }).empty());
    // Shift + down = retract
    REQUIRE(
        m.process({ button(9, true), axis(mgo::JoystickAxis::Y, 100.f) }) == Keys { mgo::key::r });
}

TEST_CASE("Joystick: right stick rapids stop when released (dead man)")
{
    mgo::JoystickKeyMapper m;
    REQUIRE(m.process({ axis(mgo::JoystickAxis::Z, 100.f) }) == Keys { mgo::key::js_rapid_right });
    REQUIRE(m.process({ axis(mgo::JoystickAxis::Z, 100.f) }).empty());
    // Letting the stick come back stops the motion
    REQUIRE(m.process({ axis(mgo::JoystickAxis::Z, 24.f) }) == Keys { mgo::key::RAPID_RELEASED });
    REQUIRE(m.process({ axis(mgo::JoystickAxis::Z, 0.f) }).empty());
    REQUIRE(m.process({ axis(mgo::JoystickAxis::R, -100.f) }) == Keys { mgo::key::js_rapid_up });
    REQUIRE(m.process({ axis(mgo::JoystickAxis::R, 0.f) }) == Keys { mgo::key::RAPID_RELEASED });
}

TEST_CASE("Joystick: a rapid's speed follows the right stick")
{
    using Axis = mgo::JoystickAxis;
    mgo::JoystickKeyMapper m;
    m.setRapidRange({ .start = 40.f, .full = 90.f });
    REQUIRE(!m.rapidAmount());
    REQUIRE(m.process({ axis(Axis::Z, -39.f) }).empty());
    REQUIRE(!m.rapidAmount());
    REQUIRE(m.process({ axis(Axis::Z, -40.f) }) == Keys { mgo::key::js_rapid_left });
    REQUIRE(m.rapidAmount().value() == Approx(0.0));
    // Pushed further, or let back a little, only the speed changes
    REQUIRE(m.process({ axis(Axis::Z, -65.f) }).empty());
    REQUIRE(m.rapidAmount().value() == Approx(0.5));
    REQUIRE(m.process({ axis(Axis::Z, -100.f) }).empty());
    REQUIRE(m.rapidAmount().value() == Approx(1.0));
    REQUIRE(m.process({ axis(Axis::Z, -36.f) }).empty());
    REQUIRE(m.rapidAmount().value() == Approx(0.0));
    REQUIRE(m.process({ axis(Axis::Z, -34.f) }) == Keys { mgo::key::RAPID_RELEASED });
    REQUIRE(!m.rapidAmount());

    SECTION("The other axis is ignored until the stick has been centred")
    {
        REQUIRE(m.process({ axis(Axis::Z, 60.f), axis(Axis::R, 50.f) })
                == Keys { mgo::key::js_rapid_right });
        REQUIRE(m.process({ axis(Axis::R, 95.f) }).empty());
        REQUIRE(m.process({ axis(Axis::R, 60.f) }).empty());
        REQUIRE(m.rapidAmount().value() == Approx(0.4));
        REQUIRE(m.process({ axis(Axis::Z, 0.f) }) == Keys { mgo::key::RAPID_RELEASED });
        REQUIRE(m.process({ axis(Axis::R, 95.f) }).empty());
        REQUIRE(m.process({ axis(Axis::R, 0.f) }).empty());
        REQUIRE(m.process({ axis(Axis::R, 95.f) }) == Keys { mgo::key::js_rapid_down });
    }

    SECTION("Flicked straight to the other side, it stops until centred")
    {
        m.process({ axis(Axis::Z, 100.f) });
        REQUIRE(m.process({ axis(Axis::Z, -100.f) }) == Keys { mgo::key::RAPID_RELEASED });
        REQUIRE(m.process({ axis(Axis::Z, -99.f) }).empty());
        REQUIRE(m.process({ axis(Axis::Z, 0.f) }).empty());
        REQUIRE(m.process({ axis(Axis::Z, -100.f) }) == Keys { mgo::key::js_rapid_left });
    }

    SECTION("Let go with the D-pad held, it still stops at once")
    {
        m.process({ axis(Axis::Z, 100.f) });
        m.process({ axis(Axis::PovX, 100.f) });
        const auto keys = m.process({ axis(Axis::Z, 0.f) });
        REQUIRE(!keys.empty());
        REQUIRE(keys.front() == mgo::key::RAPID_RELEASED);
    }

    SECTION("Held over when the device is opened, it must be centred first")
    {
        mgo::JoystickKeyMapper opened;
        REQUIRE(opened.process({ axis(Axis::Z, 80.f, true) }).empty());
        REQUIRE(opened.process({ axis(Axis::Z, 85.f) }).empty());
        REQUIRE(opened.process({ axis(Axis::Z, 0.f) }).empty());
        REQUIRE(opened.process({ axis(Axis::Z, 85.f) }) == Keys { mgo::key::js_rapid_right });
    }

    SECTION("With both ends at 99, it's all or nothing")
    {
        m.setRapidRange({ .start = 99.f, .full = 99.f });
        REQUIRE(m.process({ axis(Axis::Z, 98.f) }).empty());
        REQUIRE(m.process({ axis(Axis::Z, 99.5f) }) == Keys { mgo::key::js_rapid_right });
        REQUIRE(m.rapidAmount().value() == Approx(1.0));
    }
}

TEST_CASE("Joystick: initial state doesn't trigger anything")
{
    // When the device is opened, the driver reports each control's state
    mgo::JoystickKeyMapper m;
    REQUIRE(
        m.process({ button(0, true, true), axis(mgo::JoystickAxis::PovX, 100.f, true) }).empty());

    // A button already held at start-up isn't treated as a new press
    mgo::JoystickKeyMapper m2;
    REQUIRE(m2.process({ button(0, true, true) }).empty());
    REQUIRE(m2.process({ button(0, true) }).empty());
    REQUIRE(m2.process({ button(0, false) }).empty());
    REQUIRE(m2.process({ button(0, true) }) == Keys { mgo::key::AltW });
}

namespace {

// A config reader which returns the given values, and defaults for anything else
class TestConfigReader final : public mgo::IConfigReader {
public:
    explicit TestConfigReader(std::map<std::string, std::string> values)
        : m_values(std::move(values))
    {
    }
    std::string read(const std::string& key, const std::string& defaultValue = "") const override
    {
        const auto it = m_values.find(key);
        return it == m_values.end() ? defaultValue : it->second;
    }
    unsigned long readLong(const std::string& key, unsigned long defaultValue = 0) const override
    {
        const auto it = m_values.find(key);
        return it == m_values.end() ? defaultValue : std::stoul(it->second);
    }
    double readDouble(const std::string& key, double defaultValue = 0.0) const override
    {
        const auto it = m_values.find(key);
        return it == m_values.end() ? defaultValue : std::stod(it->second);
    }
    bool readBool(const std::string& key, bool defaultValue) const override
    {
        const auto it = m_values.find(key);
        return it == m_values.end() ? defaultValue : it->second == "true";
    }

    void set(const std::string& key, const std::string& value) override
    {
        m_values[key] = value;
    }

private:
    std::map<std::string, std::string> m_values;
};

constexpr int ALARM_PIN = 17;

} // end anonymous namespace

TEST_CASE("Manual axis: made from the config, only with a scale")
{
    mgo::MockGpio gpio(false);
    SECTION("None by default")
    {
        mgo::MockConfigReader config;
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(!model.manualAxis(3));
        REQUIRE(!model.manualAxis(4));
        // (Nor any other axis number)
        REQUIRE(!model.manualAxis(1));
        REQUIRE(!model.manualAxis(5));
    }
    SECTION("A manual axis with no scale isn't made")
    {
        TestConfigReader config({ { "Axis3Kind", "manual" } });
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(!model.manualAxis(3));
    }
    SECTION("Y and Z, on the DRO sender (simulated)")
    {
        TestConfigReader config(
            { { "Axis3Kind", "manual" },
              { "Axis3Label", "Y" },
              { "Axis3Scale", "serial" },
              { "Axis3ScaleSerialLetter", "Y" },
              { "Axis3ScaleCountsPerMm", "100" },
              { "Axis4Kind", "manual" },
              { "Axis4Label", "Z" },
              { "Axis4Scale", "serial" },
              { "Axis4ScaleSerialLetter", "Z" },
              { "Axis4ScaleCountsPerMm", "100" } });
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(model.manualAxis(3));
        REQUIRE(model.manualAxis(3)->label() == "Y");
        REQUIRE(model.manualAxis(4));
        REQUIRE(model.manualAxis(4)->label() == "Z");

        // Waits (up to 5s) for the simulated scale to catch up with a move
        const auto waitFor = [&model](int axis, double mm) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                model.checkStatus();
                const auto position = model.manualAxis(axis)->positionMm();
                if (position && std::abs(*position - mm) < 0.005) {
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            return false;
        };
        // Both start at zero
        REQUIRE(*model.manualAxis(3)->positionMm() == Approx(0.0).margin(0.005));
        REQUIRE(*model.manualAxis(4)->positionMm() == Approx(0.0).margin(0.005));
        // Wound to the other edge, then halved
        model.fakeMoveManualAxis(3, 20.0);
        REQUIRE(waitFor(3, 20.0));
        model.half(3);
        REQUIRE(waitFor(3, 10.0));
        // Z is separate
        model.setPosition(4, -1.5);
        REQUIRE(waitFor(4, -1.5));
        REQUIRE(waitFor(3, 10.0));
    }
}

TEST_CASE("Halving axis 1 or 2's position, to find a centre")
{
    mgo::MockGpio gpio(false);
    mgo::MockConfigReader config;
    mgo::Model model(gpio, config);
    model.initialise();
    model.setPosition(1, 10.0);
    model.storePosition(1);
    REQUIRE(model.getMemory(1, model.getCurrentMemorySlot()));
    model.half(1);
    REQUIRE(model.motorPosition(1) == Approx(5.0).margin(0.01));
    // (As for setting its position, the memory slots would be wrong)
    REQUIRE(!model.getMemory(1, model.getCurrentMemorySlot()));

    model.setPosition(2, -4.0);
    model.half(2);
    REQUIRE(model.getAxis2Position() == Approx(-2.0).margin(0.01));
}

TEST_CASE("A memory value typed in is stored to the nearest step")
{
    mgo::MockGpio gpio(false);
    mgo::MockConfigReader config;
    mgo::Model model(gpio, config);
    model.initialise();
    // 0.7 / 0.001 is 699.99999... in floating point, which was once
    // truncated to 699 steps (0.699 mm)
    model.storePosition(1, 0.7);
    REQUIRE(*model.getMemory(1, 0) == Approx(0.7).margin(1e-9));
    model.storePosition(2, -0.7);
    REQUIRE(*model.getMemory(2, 0) == Approx(-0.7).margin(1e-9));
    // Between steps, it goes to the nearer one
    model.storePosition(1, 0.7006);
    REQUIRE(*model.getMemory(1, 0) == Approx(0.701).margin(1e-9));
    // Going there moves to that step, and being there is seen as being there
    model.goToCurrentMemory(1);
    model.waitForMotor(1);
    REQUIRE(model.motorPosition(1) == Approx(0.701).margin(1e-9));
}

TEST_CASE("Memory slots: copy, cut, paste and undo")
{
    mgo::MockGpio gpio(false);
    mgo::MockConfigReader config;
    mgo::Model model(gpio, config);
    model.initialise();
    // Mem 1: Z 1.5 and X -2; Mem 2: Z 7 only
    model.storePosition(1, 1.5);
    model.storePosition(2, -2.0);
    model.selectNextMemorySlot();
    model.storePosition(1, 7.0);
    const auto slot = [&model](int axis, std::size_t n) { return model.getMemory(axis, n); };

    SECTION("Nothing to copy or paste yet")
    {
        model.selectNextMemorySlot(); // (Mem 3, empty)
        REQUIRE(!model.canCopyMemorySlot(0));
        REQUIRE(!model.canPasteMemorySlot(0));
        model.copyMemorySlot(0);
        REQUIRE(model.getWarning() == "Mem 3 is empty: nothing to copy");
        model.pasteMemorySlot(0);
        REQUIRE(!slot(1, 2));
    }

    SECTION("A whole slot pastes over every axis, clearing one empty in the copy")
    {
        model.copyMemorySlot(0); // (Mem 2: Z 7, X empty)
        REQUIRE(model.memoryClipboardSourceSlot(1) == 1u);
        REQUIRE(model.memoryClipboardSourceSlot(2) == 1u);
        model.selectPreviousMemorySlot();
        model.pasteMemorySlot(0);
        REQUIRE(*slot(1, 0) == Approx(7.0));
        REQUIRE(!slot(2, 0));
        // The copy is still there, and Mem 2 unchanged
        REQUIRE(*slot(1, 1) == Approx(7.0));
        REQUIRE(model.canPasteMemorySlot(0));

        // Undo puts Mem 1 back; again, the clipboard (as before the copy)
        model.undoMemory();
        REQUIRE(*slot(1, 0) == Approx(1.5));
        REQUIRE(*slot(2, 0) == Approx(-2.0));
        REQUIRE(model.canPasteMemorySlot(0));
        model.undoMemory();
        REQUIRE(!model.canPasteMemorySlot(0));
        // ... and so on back to the stores
        model.undoMemory();
        REQUIRE(!slot(1, 1));
    }

    SECTION("One axis copies and pastes only that axis, and only onto it")
    {
        model.selectPreviousMemorySlot();
        model.copyMemorySlot(2); // (X -2)
        REQUIRE(model.canPasteMemorySlot(2));
        REQUIRE(!model.canPasteMemorySlot(1));
        REQUIRE(!model.memoryClipboardSourceSlot(1));
        model.selectNextMemorySlot();
        model.pasteMemorySlot(1);
        REQUIRE(model.getWarning() == "Nothing to paste for Z: copy it first");
        REQUIRE(*slot(1, 1) == Approx(7.0));
        // Pasting the whole clipboard pastes what it has: X alone
        model.pasteMemorySlot(0);
        REQUIRE(*slot(1, 1) == Approx(7.0));
        REQUIRE(*slot(2, 1) == Approx(-2.0));
    }

    SECTION("A cut empties the slot, and undoes in one go")
    {
        model.selectPreviousMemorySlot();
        model.cutMemorySlot(1);
        REQUIRE(!slot(1, 0));
        REQUIRE(*slot(2, 0) == Approx(-2.0));
        // (Still marked, as the slot it was cut from, while it's empty)
        REQUIRE(model.memoryClipboardSourceSlot(1) == 0u);
        model.storePosition(1, 2.0);
        REQUIRE(!model.memoryClipboardSourceSlot(1));
        model.undoMemory();
        REQUIRE(model.memoryClipboardSourceSlot(1) == 0u);
        model.selectNextMemorySlot();
        model.selectNextMemorySlot();
        model.pasteMemorySlot(1);
        REQUIRE(*slot(1, 2) == Approx(1.5));
        model.undoMemory();
        REQUIRE(!slot(1, 2));
        model.undoMemory();
        REQUIRE(*slot(1, 0) == Approx(1.5));
        REQUIRE(!model.canPasteMemorySlot(0));
    }

    SECTION("Storing and clearing every axis are one undo each")
    {
        model.clearCurrentMemorySlot(0);
        REQUIRE(!slot(1, 1));
        model.undoMemory();
        REQUIRE(*slot(1, 1) == Approx(7.0));
        model.storePosition(0); // (where the axes are: 0, 0)
        REQUIRE(*slot(1, 1) == Approx(0.0));
        REQUIRE(*slot(2, 1) == Approx(0.0));
        model.undoMemory();
        REQUIRE(*slot(1, 1) == Approx(7.0));
        REQUIRE(!slot(2, 1));
    }

    SECTION("Zeroing an axis clears it from the clipboard and the undo history")
    {
        model.selectPreviousMemorySlot();
        model.copyMemorySlot(0);
        model.clearCurrentMemorySlot(2);
        model.zero(1);
        REQUIRE(!model.canPasteMemorySlot(1));
        REQUIRE(model.canPasteMemorySlot(2));
        // Undoing the clear brings back X, but never Z's old positions
        model.undoMemory();
        REQUIRE(*slot(2, 0) == Approx(-2.0));
        REQUIRE(!slot(1, 0));
        REQUIRE(!slot(1, 1));
        while (model.canUndoMemory()) {
            model.undoMemory();
        }
        REQUIRE(!slot(1, 0));
        REQUIRE(!slot(1, 1));
        model.undoMemory();
        REQUIRE(model.getWarning() == "Nothing to undo in the memory slots");
    }
}

TEST_CASE("Stepper: driver alarm stops the motor until cleared")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 0.01, 1'000.0);
    motor.setAlarmPin(ALARM_PIN, mgo::PinState::low);
    motor.setRpm(100.0);
    motor.goToStep(1'000'000);
    REQUIRE(waitFor([&] { return motor.getCurrentStep() > 10; }));
    REQUIRE(!motor.isFaulted());

    // The driver goes into alarm (e.g. the motor has stalled)
    gpio.setInputPinLevel(ALARM_PIN, mgo::PinState::low);
    REQUIRE(waitFor([&] { return motor.isFaulted(); }));
    REQUIRE(waitFor([&] { return !motor.isRunning(); }));
    const long stoppedAt = motor.getCurrentStep();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(motor.getCurrentStep() == stoppedAt);

    // While faulted, the motor refuses to move
    motor.goToStep(0);
    REQUIRE(!motor.isRunning());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(motor.getCurrentStep() == stoppedAt);

    // The fault can't be cleared while the driver is still in alarm
    REQUIRE(!motor.clearFault());
    REQUIRE(motor.isFaulted());

    // Once the driver's alarm is cleared, so can the fault be, and it moves again
    gpio.setInputPinLevel(ALARM_PIN, mgo::PinState::high);
    REQUIRE(motor.clearFault());
    REQUIRE(!motor.isFaulted());
    motor.goToStep(stoppedAt + 10);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == stoppedAt + 10);
}

TEST_CASE("Stepper: driver alarm is detected while idle")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 0.01, 1'000.0);
    motor.setAlarmPin(ALARM_PIN, mgo::PinState::high); // (active high, this time)
    gpio.setInputPinLevel(ALARM_PIN, mgo::PinState::low);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE(!motor.isFaulted());
    gpio.setInputPinLevel(ALARM_PIN, mgo::PinState::high);
    REQUIRE(waitFor([&] { return motor.isFaulted(); }));
}

TEST_CASE("Stepper: no alarm pin means no faults")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 0.01, 1'000.0);
    // Even if a pin reads as it would in alarm, it isn't being monitored
    gpio.setInputPinLevel(ALARM_PIN, mgo::PinState::low);
    motor.setRpm(100.0);
    motor.goToStep(20);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 20);
    REQUIRE(!motor.isFaulted());
}

TEST_CASE("Model:   motor fault stops all axes, and re-zeroing clears it")
{
    TestConfigReader config({ { "Axis1AlarmPin", "17" }, { "Axis1AlarmActiveLevel", "low" } });
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 100.0);
    model.setMotorSpeed(2, 100.0);
    model.goToPosition(1, 50.0);
    model.goToPosition(2, 50.0);
    REQUIRE(waitFor([&] { return model.isMotorRunning(1) && model.isMotorRunning(2); }));
    model.checkStatus();
    REQUIRE(model.getFaultMessage().empty());

    // Axis 1's driver goes into alarm: it stops by itself...
    gpio.setInputPinLevel(ALARM_PIN, mgo::PinState::low);
    REQUIRE(waitFor([&] { return !model.isMotorRunning(1); }));
    // ...and the model then stops the other axis, and reports the fault
    model.checkStatus();
    REQUIRE(!model.isMotorRunning(2));
    REQUIRE(model.getFaultMessage().find("Z MOTOR FAULT") != std::string::npos);

    // Axis 1 won't move while faulted
    const double position = model.motorPosition(1);
    model.goToPosition(1, 0.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(model.motorPosition(1) == position);

    // Re-zeroing while the driver is still in alarm doesn't clear the fault
    model.zero(1);
    REQUIRE(!model.getFaultMessage().empty());
    REQUIRE(model.getWarning().find("still in alarm") != std::string::npos);

    // Once the driver's alarm is cleared, re-zeroing clears the fault
    gpio.setInputPinLevel(ALARM_PIN, mgo::PinState::high);
    model.zero(1);
    REQUIRE(model.getFaultMessage().empty());
    REQUIRE(model.getWarning().empty());
    model.goToPosition(1, 0.5);
    model.waitForMotor(1);
    REQUIRE(model.motorPosition(1) == Approx(0.5));
}

namespace {
constexpr int LIMIT_PIN = 22;
} // end anonymous namespace

TEST_CASE("Stepper: a limit switch stops the motor until cleared")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 0.01, 1'000.0);
    gpio.setInputPinLevel(LIMIT_PIN, mgo::PinState::low); // (not pressed)
    motor.setLimitPin(LIMIT_PIN, mgo::PinState::high);
    motor.setRpm(100.0);
    motor.goToStep(1'000'000);
    REQUIRE(waitFor([&] { return motor.getCurrentStep() > 10; }));
    REQUIRE(!motor.isLimitTripped());
    REQUIRE(!motor.isLimitSwitchActive());

    // A switch is pressed: the motor stops by itself
    gpio.setInputPinLevel(LIMIT_PIN, mgo::PinState::high);
    REQUIRE(waitFor([&] { return motor.isLimitTripped(); }));
    REQUIRE(waitFor([&] { return !motor.isRunning(); }));
    REQUIRE(motor.isLimitSwitchActive());
    const long stoppedAt = motor.getCurrentStep();

    // It refuses to move (either way) until cleared
    motor.goToStep(0);
    REQUIRE(!motor.isRunning());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(motor.getCurrentStep() == stoppedAt);

    // Once cleared, it can move off the switch, which is still pressed
    motor.clearLimitTrip();
    REQUIRE(!motor.isLimitTripped());
    motor.goToStep(stoppedAt - 10);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == stoppedAt - 10);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(!motor.isLimitTripped());

    // Released, then pressed again: it trips again
    gpio.setInputPinLevel(LIMIT_PIN, mgo::PinState::low);
    std::this_thread::sleep_for(std::chrono::milliseconds(20)); // (seen released)
    motor.goToStep(1'000'000);
    REQUIRE(waitFor([&] { return motor.isRunning(); }));
    gpio.setInputPinLevel(LIMIT_PIN, mgo::PinState::high);
    REQUIRE(waitFor([&] { return motor.isLimitTripped(); }));
    REQUIRE(waitFor([&] { return !motor.isRunning(); }));
}

TEST_CASE("Stepper: an idle motor asked to move with a limit switch pressed trips at once")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 0.01, 1'000.0);
    gpio.setInputPinLevel(LIMIT_PIN, mgo::PinState::low);
    motor.setLimitPin(LIMIT_PIN, mgo::PinState::low); // (active low, this time)
    motor.setRpm(100.0);
    motor.goToStep(1'000);
    REQUIRE(motor.isLimitTripped());
    REQUIRE(!motor.isRunning());
    REQUIRE(motor.getCurrentStep() == 0);
    // Cleared while still pressed: it can move (e.g. off the switch)
    motor.clearLimitTrip();
    motor.goToStep(10);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 10);
    REQUIRE(!motor.isLimitTripped());
}

TEST_CASE("Stepper: no limit pin means no limit trips")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 0.01, 1'000.0);
    // (The mock's pins read high unless set, as if pressed if active high)
    motor.setRpm(100.0);
    motor.goToStep(20);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 20);
    REQUIRE(!motor.isLimitTripped());
    REQUIRE(!motor.isLimitSwitchActive());
}

TEST_CASE("Model:   a limit switch stops all axes, and refuses moves until cleared")
{
    TestConfigReader config({ { "LimitSwitchPin", "22" } }); // (active high by default)
    mgo::MockGpio gpio(false);
    gpio.setInputPinLevel(LIMIT_PIN, mgo::PinState::low);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 100.0);
    model.setMotorSpeed(2, 100.0);
    model.goToPosition(1, 50.0);
    model.goToPosition(2, 50.0);
    REQUIRE(waitFor([&] { return model.isMotorRunning(1) && model.isMotorRunning(2); }));
    model.checkStatus();
    REQUIRE(!model.limitSwitchTripped());
    REQUIRE(model.getFaultMessage().empty());
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::w, model));

    // A switch is pressed: both motors stop, and it's reported
    gpio.setInputPinLevel(LIMIT_PIN, mgo::PinState::high);
    REQUIRE(waitFor([&] { return !model.isMotorRunning(1) && !model.isMotorRunning(2); }));
    model.checkStatus();
    REQUIRE(model.limitSwitchTripped());
    REQUIRE(model.limitSwitchPressed());
    REQUIRE(model.getFaultMessage().find("LIMIT SWITCH: all motors stopped") != std::string::npos);

    // Only keys which don't move anything work meanwhile
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::w, model));
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::ENTER, model));
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::z, model)); // (a leader key)
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::SPACE, model));
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::clearLimitTrip, model));
    // (And the model's moves are refused by the motors anyway)
    const double z = model.motorPosition(1);
    model.goToPosition(1, 0.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(model.motorPosition(1) == z);

    // Cleared, with the switch still pressed: moves are allowed again (to
    // move off it), and the message says it's still pressed
    model.clearLimitSwitchTrip();
    model.checkStatus();
    REQUIRE(!model.limitSwitchTripped());
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::w, model));
    REQUIRE(model.getFaultMessage().find("still pressed") != std::string::npos);
    model.goToPosition(1, z - 0.5);
    model.waitForMotor(1);
    REQUIRE(model.motorPosition(1) == Approx(z - 0.5));
    gpio.setInputPinLevel(LIMIT_PIN, mgo::PinState::low); // (off the switch)
    model.checkStatus();
    REQUIRE(model.getFaultMessage().empty());
}

TEST_CASE("Model:   a limit switch stops a multi-pass")
{
    TestConfigReader config({ { "LimitSwitchPin", "22" } });
    mgo::MockGpio gpio(false);
    gpio.setInputPinLevel(LIMIT_PIN, mgo::PinState::low);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 20.0);
    model.setMotorSpeed(2, 100.0);
    model.changeMode(mgo::Mode::MultiPass);
    REQUIRE(model.setMultiPassSetup({ .cutDistance = 2.0, .feedInfeed = 0.02, .feedPerPass = 0.01 })
                .empty());
    model.multiPassGo();
    REQUIRE(model.multiPass().inProgress());
    REQUIRE(waitFor([&] {
        model.checkStatus();
        return model.multiPass().state() == mgo::MultiPass::State::Cutting;
    }));
    gpio.setInputPinLevel(LIMIT_PIN, mgo::PinState::high);
    REQUIRE(waitFor([&] {
        model.checkStatus();
        return !model.multiPass().inProgress();
    }));
    REQUIRE(model.limitSwitchTripped());
    REQUIRE(!model.isMotorRunning(1));
    REQUIRE(!model.isMotorRunning(2));
}

TEST_CASE("Model:   a locked axis isn't moved by anything")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 100.0);
    model.setMotorSpeed(2, 100.0);
    model.storePosition(1, 1.0);
    model.storePosition(2, 1.0);
    const auto stillAt = [&](double z, double x) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        model.checkStatus();
        return !model.isMotorRunning(1) && !model.isMotorRunning(2)
            && model.motorPosition(1) == Approx(z) && model.getAxis2Position() == Approx(x);
    };

    model.lockAxis(2);
    REQUIRE(model.isAxisLocked(2));
    model.goToPosition(2, 0.5);
    REQUIRE(model.getWarning() == "Unlock X first");
    model.goToCurrentMemory(2);
    model.axis2Retract();
    model.rapid(2, mgo::axisDirection(mgo::XDirection::Inwards));
    model.move(2, mgo::axisDirection(mgo::XDirection::Outwards));
    model.nudge(2, mgo::axisDirection(mgo::XDirection::Inwards), 0.1);
    model.fastReturn(2);
    REQUIRE(stillAt(0.0, 0.0));
    REQUIRE(!model.getIsAxis2Retracted());
    // Z isn't locked, so moves
    model.goToPosition(1, 0.5);
    model.waitForMotor(1);
    REQUIRE(model.motorPosition(1) == Approx(0.5));
    // Unlocking clears the warning, and X moves again
    model.unlockAxis(2);
    REQUIRE(model.getWarning().empty());
    model.goToPosition(2, 0.5);
    model.waitForMotor(2);
    REQUIRE(model.getAxis2Position() == Approx(0.5));

    model.lockAxis(1);
    model.goToCurrentMemory(1);
    REQUIRE(model.getWarning() == "Unlock Z first");
    model.rapid(1, mgo::axisDirection(mgo::ZDirection::Left));
    model.move(1, mgo::axisDirection(mgo::ZDirection::Right));
    model.nudge(1, mgo::axisDirection(mgo::ZDirection::Left), 0.1);
    model.fastReturn(1);
    model.repeatLastRelativeMove(1);
    REQUIRE(stillAt(0.5, 0.5));
    model.unlockAxis(1);
}

TEST_CASE("Model:   in a taper, Z doesn't move while X is locked")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setTaperAngle(-45.0);
    model.changeMode(mgo::Mode::Taper);
    model.lockAxis(2);
    model.goToPosition(1, -0.5);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    model.checkStatus();
    REQUIRE(!model.isMotorRunning(1));
    REQUIRE(model.motorPosition(1) == 0.0);
    REQUIRE(model.getWarning() == "Unlock X first");
}

TEST_CASE("Model:   an axis can't be locked while it's moving")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(2, 10.0);
    model.goToPosition(2, 50.0);
    REQUIRE(waitFor([&] { return model.isMotorRunning(2); }));
    model.lockAxis(2);
    REQUIRE(!model.isAxisLocked(2));
    REQUIRE(model.getWarning() == "Stop X before locking it");
    // (Z can be: it isn't moving)
    model.lockAxis(1);
    REQUIRE(model.isAxisLocked(1));
    // The warning stays while X moves, and goes once it has stopped
    model.checkStatus();
    REQUIRE(model.getWarning() == "Stop X before locking it");
    model.stopAllMotors();
    model.checkStatus();
    REQUIRE(model.getWarning().empty());
    model.lockAxis(2);
    REQUIRE(model.isAxisLocked(2));
}

TEST_CASE("Model:   a multi-pass doesn't start or continue while an axis is locked")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 200.0);
    model.setMotorSpeed(2, 100.0);
    model.storePosition(1, 0.0);
    model.storePosition(2, 0.0);
    model.selectNextMemorySlot();
    model.storePosition(1, 0.2);
    model.storePosition(2, 0.05);
    model.selectPreviousMemorySlot();
    model.changeMode(mgo::Mode::MultiPass);
    REQUIRE(model
                .setMultiPassSetup(
                    { .startMemory = 0,
                      .cutEndMemory = 1,
                      .feedEndMemory = 1,
                      .feedPerPass = 0.01,
                      .pause = true,
                      .retract = true })
                .empty());

    // Not started with X locked
    model.lockAxis(2);
    model.multiPassGo();
    REQUIRE(!model.multiPass().inProgress());
    REQUIRE(model.getWarning() == "Unlock X first");
    model.lockAxis(1);
    model.multiPassGo();
    REQUIRE(model.getWarning() == "Unlock Z and X first");
    model.unlockAxis(1);
    model.unlockAxis(2);
    REQUIRE(model.getWarning().empty());

    model.multiPassGo();
    REQUIRE(model.multiPass().inProgress());
    // Not locked during a pass
    model.lockAxis(2);
    REQUIRE(!model.isAxisLocked(2));
    model.unlockAxis(2);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (model.multiPass().state() != mgo::MultiPass::State::Paused) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        model.checkStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // Locked while paused, it doesn't carry on
    const int pass = model.multiPass().pass();
    model.lockAxis(2);
    REQUIRE(model.isAxisLocked(2));
    model.multiPassGo();
    model.checkStatus();
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Paused);
    REQUIRE(model.getWarning() == "Unlock X first");
    // Unlocked, it does
    model.unlockAxis(2);
    model.multiPassGo();
    REQUIRE(waitFor([&] {
        model.checkStatus();
        return model.multiPass().pass() > pass;
    }));
    model.stopAllMotors();
}

TEST_CASE("Commands: shortcut text")
{
    mgo::MockConfigReader lathe; // defaults: leader keys z and x
    REQUIRE(mgo::shortcutText(mgo::key::a1_g, lathe) == "z g");
    REQUIRE(mgo::shortcutText(mgo::key::a2_s, lathe) == "x s");
    REQUIRE(mgo::shortcutText(mgo::key::aAll_z, lathe) == "\\ z");
    REQUIRE(mgo::shortcutText(mgo::key::a1_ENTER, lathe) == "z Enter");
    REQUIRE(mgo::shortcutText(mgo::key::a1_ShiftENTER, lathe) == "z Shift+Enter");
    REQUIRE(mgo::shortcutText(mgo::key::aAll_ShiftENTER, lathe) == "\\ Shift+Enter");
    REQUIRE(mgo::shortcutText(mgo::key::AltW, lathe) == "Alt+w");
    REQUIRE(mgo::shortcutText(mgo::key::CtrlQ, lathe) == "Ctrl+q");
    REQUIRE(mgo::shortcutText(mgo::key::A, lathe) == "Shift+a");
    REQUIRE(mgo::shortcutText(mgo::key::threadingMode, lathe).empty()); // menu only
    REQUIRE(mgo::shortcutText(mgo::key::LBRACKET, lathe) == "[");
    REQUIRE(mgo::shortcutText(mgo::key::SIX, lathe) == "6");
    REQUIRE(mgo::shortcutText(mgo::key::F1, lathe) == "F1");

    // The mill's config uses x and c as its axis leader keys
    TestConfigReader mill({ { "Axis1Leader", "120" }, { "Axis2Leader", "99" } });
    REQUIRE(mgo::shortcutText(mgo::key::a1_g, mill) == "x g");
    REQUIRE(mgo::shortcutText(mgo::key::a2_g, mill) == "c g");
}

TEST_CASE("Commands: each command appears once")
{
    mgo::MockConfigReader config;
    const auto commands = mgo::buildCommands(config);
    REQUIRE(commands.size() > 50);
    std::set<int> keys;
    for (const auto& c : commands) {
        REQUIRE(keys.insert(c.key).second); // no key listed twice
        REQUIRE(!c.description.empty());
        REQUIRE(!c.category.empty());
    }
}

TEST_CASE("Commands: commands for a disabled axis are left out")
{
    // e.g. the rotary table config, which only has axis 1
    TestConfigReader config({ { "DisableAxis2", "true" }, { "Axis1Label", "C" } });
    const auto commands = mgo::buildCommands(config);
    for (const auto& c : commands) {
        REQUIRE((c.key & 0x2000) == 0); // no axis 2 leader commands
        REQUIRE(c.key != mgo::key::threadingMode); // modes need axis 2
        REQUIRE(c.key != mgo::key::UP);
    }
    // But axis 1's commands are there, using its name
    const auto zero = std::find_if(commands.begin(), commands.end(), [](const mgo::Command& c) {
        return c.key == mgo::key::a1_z;
    });
    REQUIRE(zero != commands.end());
    REQUIRE(zero->description == "Zero C");
}

TEST_CASE("Menu: navigation, choosing, and keys passed through")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    std::vector<mgo::Command> commands {
        { "First", "one", mgo::key::a1_z },
        { "First", "two", mgo::key::a2_z },
        { "Second",
          "three",
          mgo::key::LEFT,
          [](const mgo::Model& m) { return !m.isAxisLocked(1); } },
    };
    mgo::Menu menu(commands);
    using Type = mgo::Menu::Action::Type;
    REQUIRE(menu.categories() == std::vector<std::string> { "First", "Second" });

    menu.open();
    REQUIRE(menu.isOpen());
    REQUIRE(!menu.openCategory());
    // Into the first category, down to "two", and choose it
    REQUIRE(menu.handleKey(mgo::key::ENTER, model).type == Type::None);
    REQUIRE(menu.openCategory() == 0u);
    REQUIRE(menu.handleKey(mgo::key::DOWN, model).type == Type::None);
    REQUIRE(menu.selection() == 1);
    // Down from the bottom goes round to the top, and Up from the top to the bottom
    REQUIRE(menu.handleKey(mgo::key::DOWN, model).type == Type::None);
    REQUIRE(menu.selection() == 0);
    REQUIRE(menu.handleKey(mgo::key::UP, model).type == Type::None);
    REQUIRE(menu.selection() == 1);
    const auto chosen = menu.handleKey(mgo::key::ENTER, model);
    REQUIRE(chosen.type == Type::Command);
    REQUIRE(chosen.key == mgo::key::a2_z);
    REQUIRE(!menu.isOpen()); // choosing closes the menu

    // The gamepad's D-pad keys (w/a/s/d) navigate too; Left goes back
    menu.open();
    menu.handleKey(mgo::key::s, model, true);
    menu.handleKey(mgo::key::d, model, true);
    REQUIRE(menu.openCategory() == 1u);
    menu.handleKey(mgo::key::a, model, true);
    REQUIRE(!menu.openCategory());
    REQUIRE(menu.selection() == 1); // back on the category we came from

    // Space (stop all motors), and other keys, carry on working as normal,
    // and the menu stays open
    auto action = menu.handleKey(mgo::key::SPACE, model);
    REQUIRE(action.type == Type::PassThrough);
    REQUIRE(action.key == mgo::key::SPACE);
    action = menu.handleKey(mgo::key::AltLeft, model);
    REQUIRE(action.type == Type::PassThrough);
    REQUIRE(menu.isOpen());

    // A command that isn't available can't be chosen
    model.lockAxis(1);
    menu.handleKey(mgo::key::ENTER, model);
    REQUIRE(menu.handleKey(mgo::key::ENTER, model).type == Type::None);
    REQUIRE(menu.isOpen());
    model.unlockAxis(1);
    REQUIRE(menu.handleKey(mgo::key::ENTER, model).key == mgo::key::LEFT);

    // Esc from the top level, or Tab from anywhere, closes it
    menu.open();
    menu.handleKey(mgo::key::ESC, model);
    REQUIRE(!menu.isOpen());
    menu.open();
    menu.handleKey(mgo::key::ENTER, model);
    menu.handleKey(mgo::key::TAB, model);
    REQUIRE(!menu.isOpen());
}

TEST_CASE("Menu: the selection skips commands which can't be used")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    const auto unlocked = [](const mgo::Model& m) { return !m.isAxisLocked(1); };
    std::vector<mgo::Command> commands {
        { "Cat", "one", mgo::key::a1_z, unlocked },
        { "Cat", "two", mgo::key::a2_z },
        { "Cat", "three", mgo::key::LEFT, unlocked },
        { "Cat", "four", mgo::key::RIGHT },
    };
    mgo::Menu menu(commands);
    model.lockAxis(1);

    // Opening the category starts on the first command that can be used
    menu.open();
    menu.handleKey(mgo::key::ENTER, model);
    REQUIRE(menu.selection() == 1);
    // Down skips "three", and goes round past "one"
    menu.handleKey(mgo::key::DOWN, model);
    REQUIRE(menu.selection() == 3);
    menu.handleKey(mgo::key::DOWN, model);
    REQUIRE(menu.selection() == 1);
    menu.handleKey(mgo::key::UP, model);
    REQUIRE(menu.selection() == 3);

    // Once they can be used, they aren't skipped
    model.unlockAxis(1);
    menu.handleKey(mgo::key::UP, model);
    REQUIRE(menu.selection() == 2);

    // With none that can be used, the selection stays put
    std::vector<mgo::Command> greyed {
        { "Cat", "one", mgo::key::a1_z, unlocked },
        { "Cat", "two", mgo::key::LEFT, unlocked },
    };
    mgo::Menu greyedMenu(greyed);
    model.lockAxis(1);
    greyedMenu.open();
    greyedMenu.handleKey(mgo::key::ENTER, model);
    REQUIRE(greyedMenu.selection() == 0);
    greyedMenu.handleKey(mgo::key::DOWN, model);
    REQUIRE(greyedMenu.selection() == 0);
    greyedMenu.handleKey(mgo::key::UP, model);
    REQUIRE(greyedMenu.selection() == 0);
}

TEST_CASE("Commands: keys allowed in the current mode")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::a1_g, model));
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::threadingMode, model));
    // No X motion while X is retracted
    model.setIsAxis2Retracted(true);
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::UP, model));
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::LEFT, model));
}

TEST_CASE("Commands: modes disabled in the config")
{
    // As on the mill: no threading, tapers, chamfers or knurling, but
    // multi-pass stays (e.g. for facing or slots)
    TestConfigReader config({ { "DisabledModes", "Threading, taper,chamfer  knurling" } });
    REQUIRE(mgo::modeDisabled(config, "threading"));
    REQUIRE(mgo::modeDisabled(config, "taper"));
    REQUIRE(mgo::modeDisabled(config, "chamfer"));
    REQUIRE(mgo::modeDisabled(config, "knurling"));
    REQUIRE(!mgo::modeDisabled(config, "multipass"));
    REQUIRE(!mgo::modeDisabled(mgo::MockConfigReader(), "threading"));

    // Left out of the menu: threading's passes and auto-retract too
    const std::vector<mgo::Command> commands = mgo::buildCommands(config);
    const auto inMenu = [&](int key) {
        return std::ranges::any_of(commands, [key](const mgo::Command& c) { return c.key == key; });
    };
    for (const int key : { mgo::key::threadingMode,
                           mgo::key::threadingPasses,
                           mgo::key::toggleThreadingAutoRetract,
                           mgo::key::taperMode,
                           mgo::key::h,
                           mgo::key::knurlingMode }) {
        REQUIRE(!inMenu(key));
    }
    REQUIRE(inMenu(mgo::key::multiPassMode));
    REQUIRE(inMenu(mgo::key::retractionSetup));

    // And their keys do nothing (e.g. h, the quick chamfer's shortcut)
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::h, model));
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::H, model));
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::threadingMode, model));
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::toggleThreadingAutoRetract, model));
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::multiPassMode, model));
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::LEFT, model));
}

TEST_CASE("Joystick: menu chord")
{
    using namespace std::chrono_literals;
    const auto t0 = mgo::JoystickKeyMapper::Clock::now();
    mgo::JoystickKeyMapper m;
    m.setMenuChord(4, 6); // previous + next memory slot

    // Both pressed together toggles the menu, and neither does its own thing
    REQUIRE(m.process({ button(4, true) }, t0).empty());
    REQUIRE(m.process({ button(6, true) }, t0 + 50ms) == Keys { mgo::key::TAB });
    REQUIRE(m.process({ button(4, false), button(6, false) }, t0 + 300ms).empty());
    REQUIRE(m.process({}, t0 + 600ms).empty());

    // Either order works
    REQUIRE(m.process({ button(6, true) }, t0 + 1s).empty());
    REQUIRE(m.process({ button(4, true) }, t0 + 1s + 20ms) == Keys { mgo::key::TAB });
    m.process({ button(4, false), button(6, false) }, t0 + 1500ms);

    // A quick tap of one acts as soon as it's released
    REQUIRE(m.process({ button(4, true) }, t0 + 2s).empty());
    REQUIRE(m.process({ button(4, false) }, t0 + 2s + 80ms) == Keys { mgo::key::LBRACKET });
    REQUIRE(m.process({}, t0 + 3s).empty()); // and only once

    // Held down without the other, it acts once the chord window has passed
    REQUIRE(m.process({ button(6, true) }, t0 + 4s).empty());
    REQUIRE(m.process({}, t0 + 4s + 100ms).empty());
    REQUIRE(m.process({}, t0 + 4s + 150ms) == Keys { mgo::key::RBRACKET });
    // ...and the other pressed after that is just itself, not the chord
    REQUIRE(m.process({ button(4, true) }, t0 + 4s + 400ms).empty());
    REQUIRE(m.process({ button(4, false) }, t0 + 4s + 450ms) == Keys { mgo::key::LBRACKET });
    REQUIRE(m.process({ button(6, false) }, t0 + 5s).empty());

    // Other buttons are unaffected, including while a chord button is held back
    REQUIRE(m.process({ button(4, true), button(5, true) }, t0 + 6s) == Keys { mgo::key::SPACE });
    REQUIRE(
        m.process({ button(4, false), button(5, false) }, t0 + 6s + 50ms)
        == Keys { mgo::key::LBRACKET });
}

TEST_CASE("Joystick: without a menu chord, buttons act at once")
{
    mgo::JoystickKeyMapper m;
    REQUIRE(m.process({ button(4, true) }) == Keys { mgo::key::LBRACKET });
    REQUIRE(m.process({ button(6, true) }) == Keys { mgo::key::RBRACKET });
}

TEST_CASE("Menu: hotkeys")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    mgo::Menu menu(mgo::buildCommands(config));
    using Type = mgo::Menu::Action::Type;

    // M (Modes), then T (Threading)
    menu.open();
    REQUIRE(menu.handleKey(mgo::key::m, model).type == Type::None);
    REQUIRE(menu.categories().at(*menu.openCategory()) == "Modes");
    auto action = menu.handleKey(mgo::key::t, model);
    REQUIRE(action.type == Type::Command);
    REQUIRE(action.key == mgo::key::threadingMode);
    REQUIRE(!menu.isOpen());

    // Upper case works too
    menu.open();
    menu.handleKey(mgo::key::Y, model);
    REQUIRE(menu.handleKey(mgo::key::Q, model).key == mgo::key::CtrlQ);

    // A letter which isn't a hotkey does nothing while the menu is open (it
    // doesn't act as its usual shortcut)
    menu.open();
    REQUIRE(menu.handleKey(mgo::key::z, model).type == Type::None);
    REQUIRE(!menu.openCategory());
    REQUIRE(menu.isOpen());

    // Axis locks' hotkeys are the axes' names
    menu.handleKey(mgo::key::l, model);
    REQUIRE(menu.handleKey(mgo::key::x, model).key == mgo::key::a2_k);

    // Letters from the gamepad are never hotkeys: its D-pad (w/a/s/d)
    // navigates, and its buttons (e.g. m: store memory) work as normal
    menu.open();
    action = menu.handleKey(mgo::key::m, model, true);
    REQUIRE(action.type == Type::PassThrough);
    REQUIRE(action.key == mgo::key::m);
    REQUIRE(!menu.openCategory());
    menu.handleKey(mgo::key::s, model, true);
    REQUIRE(menu.selection() == 1);

    // Ctrl and Alt + letter aren't hotkeys either (e.g. Ctrl+Q still quits)
    REQUIRE(menu.handleKey(mgo::key::CtrlQ, model).type == Type::PassThrough);
    REQUIRE(menu.handleKey(mgo::key::AltW, model).type == Type::PassThrough);

    // A hotkey for a command which isn't available selects it, but doesn't
    // choose it
    model.lockAxis(1);
    menu.handleKey(mgo::key::ESC, model);
    menu.open();
    menu.handleKey(mgo::key::m, model);
    // (Threading passes: only in threading mode. After threading, taper,
    // quick chamfer and multi-pass)
    REQUIRE(menu.handleKey(mgo::key::n, model).type == Type::None);
    REQUIRE(menu.isOpen());
    REQUIRE(menu.selection() == 4);
}

TEST_CASE("Commands: menu hotkeys are unique within each list")
{
    TestConfigReader mill({ { "Axis1Label", "X" }, { "Axis2Label", "C" } });
    mgo::MockConfigReader lathe;
    for (const mgo::IConfigReader* config :
         std::vector<const mgo::IConfigReader*> { &lathe, &mill }) {
        const auto commands = mgo::buildCommands(*config);
        std::map<std::string, std::set<char>> used;
        std::set<char> categoryKeys;
        for (const auto& c : commands) {
            if (c.hotkey) {
                REQUIRE(used[c.category].insert(c.hotkey).second);
            }
            const char ck = mgo::categoryHotkey(c.category);
            REQUIRE(ck != 0);
            categoryKeys.insert(ck);
        }
        // Each category has its own
        std::set<std::string> categories;
        for (const auto& c : commands) {
            categories.insert(c.category);
        }
        REQUIRE(categoryKeys.size() == categories.size());
    }
}

TEST_CASE("Commands: hints after a leader key")
{
    mgo::MockConfigReader config;
    const auto commands = mgo::buildCommands(config);
    const auto keysFor = [&commands](mgo::KeyMode mode) {
        std::set<int> keys;
        for (const mgo::Command* c : mgo::commandsForLeader(commands, mode)) {
            keys.insert(c->key);
        }
        return keys;
    };

    const auto axis1 = keysFor(mgo::KeyMode::Axis1);
    REQUIRE(axis1.contains(mgo::key::a1_g));
    REQUIRE(axis1.contains(mgo::key::a1_z));
    REQUIRE(!axis1.contains(mgo::key::a2_g));
    // The menu-only codes look as if they have the axis 1 leader's bit set
    REQUIRE(!axis1.contains(mgo::key::threadingMode));
    REQUIRE(!axis1.contains(mgo::key::clearLimitTrip));
    // (All of them, which are 7000 to 7999, and none shows a shortcut)
    for (const mgo::Command& c : commands) {
        if (c.key >= 7000 && c.key < 8000) {
            INFO(c.description);
            REQUIRE(!axis1.contains(c.key));
            REQUIRE(mgo::shortcutText(c.key, config).empty());
        }
    }

    const auto axis2 = keysFor(mgo::KeyMode::Axis2);
    REQUIRE(axis2.contains(mgo::key::a2_s));
    REQUIRE(!axis2.contains(mgo::key::a1_s));

    const auto both = keysFor(mgo::KeyMode::AxisAll);
    REQUIRE(both.contains(mgo::key::aAll_z));
    REQUIRE(!both.contains(mgo::key::a1_z));

    REQUIRE(keysFor(mgo::KeyMode::None).empty());
    // Halving follows each motorised axis's leader
    REQUIRE(axis1.contains(mgo::key::a1_h));
    REQUIRE(axis2.contains(mgo::key::a2_h));
    // No manual axes by default
    REQUIRE(keysFor(mgo::KeyMode::Axis3).empty());
    REQUIRE(keysFor(mgo::KeyMode::Axis4).empty());

    // The key to press after the leader
    REQUIRE(mgo::followUpKeyName(mgo::key::a1_g) == "g");
    REQUIRE(mgo::followUpKeyName(mgo::key::a2_ENTER) == "Enter");
    REQUIRE(mgo::followUpKeyName(mgo::key::aAll_DELETE) == "Delete");
    REQUIRE(mgo::followUpKeyName(mgo::key::a1_FULLSTOP) == ".");
}

TEST_CASE("Commands: re-basing from the scale is only offered with a scale on axis 1")
{
    const auto hasRebase = [](const mgo::IConfigReader& config) {
        const auto commands = mgo::buildCommands(config);
        for (const mgo::Command* c : mgo::commandsForLeader(commands, mgo::KeyMode::Axis1)) {
            if (c->key == mgo::key::a1_b) {
                return c->description == "Re-base X from its scale";
            }
        }
        return false;
    };
    const TestConfigReader mill({ { "Axis1Label", "X" }, { "Axis1Scale", "serial" } });
    REQUIRE(hasRebase(mill));
    const TestConfigReader noScale({ { "Axis1Label", "X" } });
    REQUIRE(!hasRebase(noScale));
    REQUIRE(mgo::followUpKeyName(mgo::key::a1_b) == "b");
}

TEST_CASE("Commands: the manual axes (e.g. the mill's Y and Z)")
{
    TestConfigReader config(
        { { "Axis3Kind", "manual" },
          { "Axis3Label", "Y" },
          { "Axis3Leader", "121" },
          { "Axis4Kind", "manual" },
          { "Axis4Label", "Z" },
          { "Axis4Leader", "122" },
          { "Axis1Label", "X" },
          { "Axis1Leader", "120" },
          { "Axis2Label", "A" } });
    const auto commands = mgo::buildCommands(config);
    const auto keysFor = [&commands](mgo::KeyMode mode) {
        std::set<int> keys;
        for (const mgo::Command* c : mgo::commandsForLeader(commands, mode)) {
            keys.insert(c->key);
        }
        return keys;
    };
    // (Zero, set, go to and halve, and its memory slot: store, go to, enter a
    // value and clear)
    REQUIRE(
        keysFor(mgo::KeyMode::Axis3)
        == std::set<int> { mgo::key::a3_z,
                           mgo::key::a3_s,
                           mgo::key::a3_g,
                           mgo::key::a3_h,
                           mgo::key::a3_m,
                           mgo::key::a3_ENTER,
                           mgo::key::a3_i,
                           mgo::key::a3_DELETE,
                           mgo::key::a3_CtrlC,
                           mgo::key::a3_CtrlX,
                           mgo::key::a3_CtrlV });
    REQUIRE(
        keysFor(mgo::KeyMode::Axis4)
        == std::set<int> { mgo::key::a4_z,
                           mgo::key::a4_s,
                           mgo::key::a4_g,
                           mgo::key::a4_h,
                           mgo::key::a4_m,
                           mgo::key::a4_ENTER,
                           mgo::key::a4_i,
                           mgo::key::a4_DELETE,
                           mgo::key::a4_CtrlC,
                           mgo::key::a4_CtrlX,
                           mgo::key::a4_CtrlV });

    REQUIRE(!keysFor(mgo::KeyMode::Axis1).contains(mgo::key::a3_z));
    REQUIRE(mgo::shortcutText(mgo::key::a3_z, config) == "y z");
    REQUIRE(mgo::shortcutText(mgo::key::a4_h, config) == "z h");
    REQUIRE(mgo::followUpKeyName(mgo::key::a4_s) == "s");
    const auto described = [&commands](int k) {
        const auto it = std::find_if(
            commands.begin(), commands.end(), [k](const mgo::Command& c) { return c.key == k; });
        return it == commands.end() ? std::string() : it->description;
    };
    REQUIRE(described(mgo::key::a3_h) == "Halve Y (to find a centre)");
    REQUIRE(described(mgo::key::a4_z) == "Zero Z");
    REQUIRE(described(mgo::key::a3_g) == "Go to Y position by hand...");
    REQUIRE(described(mgo::key::a4_i) == "Enter a Z value for slot...");
    REQUIRE(mgo::followUpKeyName(mgo::key::a3_ENTER) == mgo::followUpKeyName(mgo::key::a1_ENTER));
    // (Z isn't left out of going to a slot by this config)
    REQUIRE(described(mgo::key::aAll_ENTER) == "Go to slot: X, A, Y and Z");
    REQUIRE(described(mgo::key::m) == "Store every axis in slot");
    // \ z zeroes them too
    REQUIRE(described(mgo::key::aAll_z) == "Zero all axes");
    // Without manual axes, it's the two motorised ones
    const TestConfigReader latheConfig({});
    const auto lathe = mgo::buildCommands(latheConfig);
    const auto it = std::find_if(lathe.begin(), lathe.end(), [](const mgo::Command& c) {
        return c.key == mgo::key::aAll_z;
    });
    REQUIRE(it != lathe.end());
    REQUIRE(it->description == "Zero Z and X");
}

TEST_CASE("Commands: shut down is shown, but unavailable, in mock builds")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    const auto commands = mgo::buildCommands(config);
    const auto shutdown = std::find_if(commands.begin(), commands.end(), [](const mgo::Command& c) {
        return c.key == mgo::key::ASTERISK;
    });
    REQUIRE(shutdown != commands.end());
    REQUIRE(shutdown->category == "System");
    // (The tests are always built with FAKE)
    REQUIRE(!mgo::isAvailable(*shutdown, model));
}

TEST_CASE("Commands: the memory slot commands need something in the slot")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    const auto commands = mgo::buildCommands(config);
    const auto available = [&commands, &model](int k) {
        const auto it = std::find_if(
            commands.begin(), commands.end(), [k](const mgo::Command& c) { return c.key == k; });
        REQUIRE(it != commands.end());
        return mgo::isAvailable(*it, model);
    };
    const std::vector<int> axis1Keys { mgo::key::a1_ENTER, mgo::key::a1_f, mgo::key::a1_DELETE };
    const std::vector<int> axis2Keys { mgo::key::a2_ENTER, mgo::key::a2_f, mgo::key::a2_DELETE };
    const std::vector<int> bothKeys { mgo::key::aAll_ENTER, mgo::key::aAll_f, mgo::key::DELETE };

    // An empty slot: none of them, but storing or entering a value is fine
    for (const auto k : axis1Keys) {
        REQUIRE(!available(k));
    }
    for (const auto k : axis2Keys) {
        REQUIRE(!available(k));
    }
    for (const auto k : bothKeys) {
        REQUIRE(!available(k));
    }
    REQUIRE(available(mgo::key::a1_m));
    REQUIRE(available(mgo::key::a2_i));

    // Only Z stored: Z's and both axes' commands, but not X's
    model.storePosition(1);
    for (const auto k : axis1Keys) {
        REQUIRE(available(k));
    }
    for (const auto k : axis2Keys) {
        REQUIRE(!available(k));
    }
    for (const auto k : bothKeys) {
        REQUIRE(available(k));
    }

    // Another slot is empty again
    model.selectNextMemorySlot();
    REQUIRE(!available(mgo::key::a1_ENTER));
    REQUIRE(!available(mgo::key::aAll_f));
    model.selectPreviousMemorySlot();
    REQUIRE(available(mgo::key::a1_ENTER));

    // Cleared again
    model.clearCurrentMemorySlot(1);
    REQUIRE(!available(mgo::key::a1_ENTER));
    REQUIRE(!available(mgo::key::DELETE));
}

TEST_CASE("Model:   diameter, for the surface speed")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    // Not known until the X position has been set as a diameter
    REQUIRE(!model.getDiameterMm().has_value());
    model.setPosition(2, 12.7); // as setting X to a diameter of 25.4 does
    model.diameterIsSet();
    REQUIRE(model.getDiameterMm() == Approx(25.4).margin(0.001));
}

TEST_CASE("Model:   display units")
{
    // Axis 2 in degrees, as on the rotary table setups
    TestConfigReader config({ { "Axis2DisplayUnits", "deg" } });
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    REQUIRE(model.getDisplayUnits() == mgo::DisplayUnits::Metric);
    REQUIRE(model.axisUnitName(1) == "mm");
    REQUIRE(model.toDisplayUnits(1, 25.4) == 25.4);

    model.toggleDisplayUnits();
    REQUIRE(model.getDisplayUnits() == mgo::DisplayUnits::Imperial);
    // Lengths are converted...
    REQUIRE(model.isLengthAxis(1));
    REQUIRE(model.axisUnitName(1) == "in");
    REQUIRE(model.toDisplayUnits(1, 25.4) == Approx(1.0));
    REQUIRE(model.fromDisplayUnits(1, 0.5) == Approx(12.7));
    REQUIRE(model.axisDecimals(1) == 4);
    // (Axis 1's conversion factor is -1/1000 by default, so -25400 steps is 25.4mm)
    REQUIRE(model.formatPosition(1, 25.4) == " 1.0000");
    // ...but an axis in degrees isn't
    REQUIRE(!model.isLengthAxis(2));
    REQUIRE(model.axisUnitName(2) == "deg");
    REQUIRE(model.toDisplayUnits(2, 90.0) == 90.0);
    REQUIRE(model.fromDisplayUnits(2, 90.0) == 90.0);

    model.toggleDisplayUnits();
    REQUIRE(model.getDisplayUnits() == mgo::DisplayUnits::Metric);
}

TEST_CASE("Commands: wording follows the display units")
{
    mgo::MockConfigReader config;
    const auto find = [](const std::vector<mgo::Command>& commands, int key) {
        return std::find_if(commands.begin(), commands.end(), [key](const mgo::Command& c) {
            return c.key == key;
        });
    };
    const auto metric = mgo::buildCommands(config, mgo::DisplayUnits::Metric);
    REQUIRE(find(metric, mgo::key::a)->description == "Z left 0.05mm");
    REQUIRE(find(metric, mgo::key::u)->description == "Show inches");
    const auto imperial = mgo::buildCommands(config, mgo::DisplayUnits::Imperial);
    REQUIRE(find(imperial, mgo::key::a)->description == "Z left 0.0020in");
    REQUIRE(find(imperial, mgo::key::ONE)->description == "Z speed preset 1: 0.787 in/min");
    REQUIRE(find(imperial, mgo::key::u)->description == "Show mm");
}

TEST_CASE("Commands: threading auto-retract's state is in its wording")
{
    mgo::MockConfigReader config;
    const auto description = [&](bool on) {
        for (const auto& c : mgo::buildCommands(config, mgo::DisplayUnits::Metric, on)) {
            if (c.key == mgo::key::toggleThreadingAutoRetract) {
                return c.description;
            }
        }
        return std::string();
    };
    REQUIRE(description(true) == "Auto-retract is ON (threading)");
    REQUIRE(description(false) == "Auto-retract is OFF (threading)");
    // Menu only: it's rarely changed
    REQUIRE(mgo::shortcutText(mgo::key::toggleThreadingAutoRetract, config).empty());
}

TEST_CASE("Model:   threading auto-retract starts as the config says, and toggles")
{
    mgo::MockGpio gpio(false);
    mgo::MockConfigReader off;
    mgo::Model model(gpio, off);
    REQUIRE(!model.threadingAutoRetract());
    model.toggleThreadingAutoRetract();
    REQUIRE(model.threadingAutoRetract());
    TestConfigReader on({ { "ThreadingAutoRetract", "true" } });
    mgo::Model model2(gpio, on);
    REQUIRE(model2.threadingAutoRetract());
}

TEST_CASE("Model:   zeroing or setting X clears the diameter")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    const auto setDiameter = [&model] {
        model.setPosition(2, 12.7);
        model.diameterIsSet();
        model.checkStatus();
        REQUIRE(model.getDiameterMm().has_value());
        REQUIRE(model.getGeneralStatus().find("Diameter") != std::string::npos);
    };

    setDiameter();
    model.zero(2);
    REQUIRE(!model.getDiameterMm().has_value());
    REQUIRE(model.getGeneralStatus() == mgo::DEFAULT_GENERAL_STATUS);

    setDiameter();
    model.setPosition(2, 3.0); // (not as a diameter)
    REQUIRE(!model.getDiameterMm().has_value());

    // Moving X doesn't affect it
    setDiameter();
    model.setMotorSpeed(2, 100.0);
    model.goToPosition(2, 10.0);
    model.waitForMotor(2);
    REQUIRE(model.getDiameterMm() == Approx(20.0).margin(0.01));
}

TEST_CASE("Model:   the diameter doesn't change as X retracts and unretracts")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setPosition(2, 10.0);
    model.diameterIsSet();
    model.checkStatus();
    const std::string status = model.getGeneralStatus();
    REQUIRE(model.getDiameterMm() == Approx(20.0).margin(0.01));

    // Throughout the retract and the unretract
    bool unchanged = true;
    const auto check = [&] {
        unchanged = unchanged && std::abs(*model.getDiameterMm() - 20.0) < 0.01
            && model.getGeneralStatus() == status;
    };
    const auto runAndCheck = [&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        do {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            model.checkStatus();
            check();
        } while (model.isMotorRunning(2));
        model.checkStatus();
        check();
    };
    model.axis2Retract();
    REQUIRE(model.getIsAxis2Retracted());
    runAndCheck();
    REQUIRE(std::abs(model.motorPosition(2) - 10.0) > 1.0); // (it did retract)
    model.axis2Retract(); // (unretract)
    runAndCheck();
    REQUIRE(!model.getIsAxis2Retracted());
    REQUIRE(model.motorPosition(2) == Approx(10.0).margin(0.01));
    REQUIRE(unchanged);
}

TEST_CASE("Model:   X retracts by Axis2RetractionDistance")
{
    for (const auto direction : { mgo::XDirection::Outwards, mgo::XDirection::Inwards }) {
        TestConfigReader config({ { "Axis2RetractionDistance", "0.5" } });
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        model.setRetractionDirection(direction);
        const double intoWork = model.multiPassPositions().feedIntoWork;
        model.axis2Retract();
        REQUIRE(runUntilStopped(model));
        REQUIRE(model.getIsAxis2Retracted());
        // (Out: the opposite way to into the work)
        REQUIRE(model.motorPosition(2) * intoWork == Approx(-0.5).margin(0.001));
        model.axis2Retract();
        REQUIRE(runUntilStopped(model));
        REQUIRE(!model.getIsAxis2Retracted());
        REQUIRE(model.motorPosition(2) == Approx(0.0).margin(0.001));
    }
}

TEST_CASE("Model:   a multi-pass retracts to just clear of its start, e.g. in a bore")
{
    // Boring: X retracts inwards, and a fixed 2 mm could move the back of the
    // boring bar into the far side of a small bore. The passes go 0.1 mm into
    // the work in two, and each retract is to the start (where the tool
    // touched the bore) plus MultiPassRetractClearance
    TestConfigReader config({ { "MultiPassRetractClearance", "0.3" } });
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setRetractionDirection(mgo::XDirection::Inwards);
    model.setMotorSpeed(1, 200.0);
    model.setMotorSpeed(2, 100.0);
    const double intoWork = model.multiPassPositions().feedIntoWork;
    model.changeMode(mgo::Mode::MultiPass);
    REQUIRE(model
                .setMultiPassSetup(
                    { .cutDistance = 0.2,
                      .feedInfeed = 0.1,
                      .feedPerPass = 0.05,
                      .pause = false,
                      .retract = true })
                .empty());
    const double start = model.getMultiPassRange().feedStart;
    REQUIRE(model.multiPass().plan().retractTo == std::nullopt); // (not started yet)
    model.multiPassGo();
    REQUIRE(model.getWarning().empty());
    REQUIRE(model.multiPass().plan().retractTo.has_value());
    REQUIRE(*model.multiPass().plan().retractTo == Approx(start - 0.3 * intoWork));

    // How far out from the start X went, while retracted, on each pass
    std::map<int, double> furthestOut;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (model.multiPass().inProgress()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        model.checkStatus();
        const double out = (start - model.motorPosition(2)) * intoWork;
        double& furthest = furthestOut[model.multiPass().pass()];
        furthest = std::max(furthest, out);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(furthestOut.at(1) == Approx(0.3).margin(0.001));
    REQUIRE(furthestOut.at(2) == Approx(0.3).margin(0.001));
    REQUIRE(model.motorPosition(2) == Approx(start + 0.1 * intoWork).margin(0.001));
}

TEST_CASE("Threading: auto-retract at the end of a pass")
{
    using mgo::ThreadingStopAction;
    using mgo::threadingStopAction;
    // A cut (tool in) reaching its end retracts; a return (tool out) reaching
    // its end brings the tool back in
    REQUIRE(threadingStopAction(true, false, false, true) == ThreadingStopAction::RetractOut);
    REQUIRE(threadingStopAction(true, true, true, true) == ThreadingStopAction::RetractIn);
    // Stopped short (e.g. the spindle sped up too much): retract a tool that's
    // in, but never bring one in
    REQUIRE(threadingStopAction(false, false, false, true) == ThreadingStopAction::RetractOut);
    REQUIRE(threadingStopAction(false, true, true, true) == ThreadingStopAction::None);
    // ...and don't move X at all if the spindle has stopped
    REQUIRE(threadingStopAction(false, false, false, false) == ThreadingStopAction::None);
    // If the user retracted or unretracted X during the move, leave it alone
    REQUIRE(threadingStopAction(true, false, true, true) == ThreadingStopAction::None);
    REQUIRE(threadingStopAction(true, true, false, true) == ThreadingStopAction::None);
}

TEST_CASE("Encoder: Lost pulses are detected")
{
    FakeTickGpio gpio(0);
    mgo::RotaryEncoder re(gpio, RE_PIN_A, RE_PIN_B, 4, 1.f);
    uint32_t tick = 100'000;
    const auto feed = [&](uint32_t gap) {
        tick += gap;
        feedEncoderPulse(re, tick);
    };
    // A few revolutions at a steady speed, so the speed is known
    for (int n = 0; n < 12; ++n) {
        feed(20'000);
    }
    REQUIRE(re.getLostPulseEvents() == 0);

    // A gap, then pulses at the same rate as before: pulses were lost
    feed(300'000);
    REQUIRE(re.getLostPulseEvents() == 0); // (can't tell until the next pulse)
    feed(20'000);
    REQUIRE(re.getLostPulseEvents() == 1);
    REQUIRE(re.getLastLostPulseGapMicroseconds() == 300'000);
    for (int n = 0; n < 12; ++n) {
        feed(20'000);
    }

    // A gap, then slow pulses: the spindle really is slowing (or stopping)
    feed(300'000);
    feed(200'000);
    REQUIRE(re.getLostPulseEvents() == 1);
    for (int n = 0; n < 12; ++n) {
        feed(20'000);
    }

    // A long gap is the spindle being stopped and started again
    feed(3'000'000);
    feed(20'000);
    REQUIRE(re.getLostPulseEvents() == 1);
}

TEST_CASE("Stepper: Spinning when idle")
{
    mgo::MockGpio gpio(false);
    mgo::StepperMotor motor(gpio, 0, 0, 0, 1'000, 1.0, 10'000.0);
    motor.setSpinWhenIdle(true);
    motor.setRpm(500.0);
    motor.goToStep(50);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == 50);
    motor.goToStep(1'000'000);
    gpio.delayMicroSeconds(1'000);
    REQUIRE(motor.isRunning());
    motor.stop();
    REQUIRE(!motor.isRunning());
    // Back to sleeping when idle, it still moves
    motor.setSpinWhenIdle(false);
    const long step = motor.getCurrentStep();
    motor.goToStep(step + 20);
    motor.wait();
    REQUIRE(motor.getCurrentStep() == step + 20);
}

TEST_CASE("Sequence: runs each step once the one before is done")
{
    std::vector<std::string> log;
    bool firstDone = false;
    mgo::MotionSequence seq;
    seq.start(
        { { [&] { log.push_back("first"); }, [&] { return firstDone; } },
          { [&] { log.push_back("second"); }, {} } },
        [&] { log.push_back("end"); });
    // The first step's action runs at once, then we wait for it
    REQUIRE(log == std::vector<std::string> { "first" });
    REQUIRE(seq.isRunning());
    REQUIRE(seq.advance());
    REQUIRE(log == std::vector<std::string> { "first" });
    // Once it's done, the second (which is done at once) runs, and that's the end
    firstDone = true;
    REQUIRE(!seq.advance());
    REQUIRE(!seq.isRunning());
    REQUIRE(log == std::vector<std::string> { "first", "second", "end" });
    // (Nothing more happens)
    REQUIRE(!seq.advance());
    REQUIRE(log.size() == 3);
}

TEST_CASE("Sequence: steps which are done at once all run in start()")
{
    int actions = 0;
    int ends = 0;
    mgo::MotionSequence seq;
    seq.start({ { [&] { ++actions; }, [] { return true; } }, { [&] { ++actions; }, {} } }, [&] {
        ++ends;
    });
    REQUIRE(actions == 2);
    REQUIRE(ends == 1);
    REQUIRE(!seq.isRunning());

    // An empty sequence just ends
    seq.start({}, [&] { ++ends; });
    REQUIRE(ends == 2);
    REQUIRE(!seq.isRunning());
}

TEST_CASE("Sequence: cancelling")
{
    int secondRan = 0;
    int ends = 0;
    mgo::MotionSequence seq;
    seq.start({ { [] { }, [] { return false; } }, { [&] { ++secondRan; }, {} } }, [&] { ++ends; });
    seq.cancel();
    REQUIRE(!seq.isRunning());
    REQUIRE(ends == 1); // (onEnd is called when cancelled, too)
    REQUIRE(!seq.advance());
    REQUIRE(secondRan == 0);
    seq.cancel(); // (does nothing now)
    REQUIRE(ends == 1);

    // Starting another sequence cancels the one running
    int firstEnds = 0;
    seq.start({ { [] { }, [] { return false; } } }, [&] { ++firstEnds; });
    seq.start({ { [] { }, [] { return false; } } }, [&] { ++ends; });
    REQUIRE(firstEnds == 1);
    REQUIRE(seq.isRunning());

    // A step's action can cancel its own sequence (e.g. by stopping all motors)
    bool stepDone = false;
    seq.start(
        { { [] { }, [&] { return stepDone; } },
          { [&] { seq.cancel(); }, {} },
          { [&] { ++secondRan; }, {} } });
    stepDone = true;
    REQUIRE(!seq.advance());
    REQUIRE(secondRan == 0);
}

TEST_CASE("Model:   moves, rapids and nudges go the same way, as the flip setting says")
{
    // Forward (left or up) raises the step count unless the axis is flipped,
    // whatever the conversion factor's sign. A nudge used to take its way
    // from that sign, which turned the mill's rotary table (a positive
    // conversion, not flipped) the opposite way to its arrow keys
    struct Machine {
        std::string name;
        std::map<std::string, std::string> settings;
        std::array<int, 2> forwardSign; // axis 1's and 2's
    };
    const std::vector<Machine> machines {
        { "lathe",
          { { "Axis1ConversionNumerator", "-1" },
            { "Axis1ConversionDivisor", "1000" },
            { "Axis2ConversionNumerator", "-1" },
            { "Axis2ConversionDivisor", "2400" } },
          { 1, 1 } },
        { "mill",
          { { "Axis1ConversionNumerator", "2" },
            { "Axis1ConversionDivisor", "6400" },
            { "Axis1MotorFlipDirection", "true" },
            { "Axis2ConversionNumerator", "5" },
            { "Axis2ConversionDivisor", "4000" } },
          { -1, 1 } },
    };
    for (const auto& machine : machines) {
        TestConfigReader config(machine.settings);
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(runUntilStopped(model));
        for (const int axis : { 1, 2 }) {
            INFO(machine.name << ", axis " << axis);
            const int forward = machine.forwardSign.at(axis - 1);
            for (const auto direction : { mgo::AxisDirection::Forward, mgo::AxisDirection::Back }) {
                const int sign = direction == mgo::AxisDirection::Forward ? forward : -forward;
                INFO((direction == mgo::AxisDirection::Forward ? "forward" : "back"));
                for (const bool rapid : { false, true }) {
                    INFO((rapid ? "rapid" : "move"));
                    const long before = model.motorStep(axis);
                    if (rapid) {
                        model.rapid(axis, direction);
                    } else {
                        model.move(axis, direction);
                    }
                    REQUIRE(waitFor([&] { return model.motorStep(axis) != before; }));
                    model.stopAllMotors();
                    REQUIRE((model.motorStep(axis) - before) * sign > 0);
                    REQUIRE(runUntilStopped(model));
                }
                INFO("nudge");
                const long before = model.motorStep(axis);
                const double beforeMm = model.motorPosition(axis);
                model.nudge(axis, direction, 0.1);
                REQUIRE(runUntilStopped(model));
                REQUIRE((model.motorStep(axis) - before) * sign > 0);
                REQUIRE(std::abs(model.motorPosition(axis) - beforeMm) == Approx(0.1));
            }
        }
    }
}

TEST_CASE("Model:   a nudge doesn't block, and restores the speed when done")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 40.0);
    // (At the nudge speed, 1mm takes over half a second)
    model.nudge(1, mgo::axisDirection(mgo::ZDirection::Left), 1.0);
    REQUIRE(model.isMotionSequenceRunning());
    REQUIRE(model.isMotorRunning(1));
    REQUIRE(runUntilStopped(model));
    REQUIRE(std::abs(model.motorPosition(1)) == Approx(1.0));
    REQUIRE(model.motorSpeed(1) == Approx(40.0));

    // Stopping all motors part way cancels it, and still restores the speed
    model.setMotorSpeed(2, 20.0);
    model.nudge(2, mgo::axisDirection(mgo::XDirection::Inwards), 1.0);
    REQUIRE(model.isMotionSequenceRunning());
    REQUIRE(waitFor([&] { return std::abs(model.motorPosition(2)) > 0.01; }));
    model.stopAllMotors();
    REQUIRE(!model.isMotionSequenceRunning());
    REQUIRE(!model.isMotorRunning(2));
    REQUIRE(std::abs(model.motorPosition(2)) < 1.0);
    REQUIRE(model.motorSpeed(2) == Approx(20.0));
}

TEST_CASE("Model:   a rapid from the gamepad's stick changes speed with it")
{
    TestConfigReader config({ { "Axis1ConversionNumerator", "2" },
                              { "Axis1ConversionDivisor", "6400" },
                              { "Axis1StepsPerRev", "4000" },
                              { "Axis1MaxMotorRpm", "640" },
                              { "Axis1RapidMinSpeed", "10" } });
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    REQUIRE(runUntilStopped(model));
    model.setMotorSpeed(1, 40.0);
    const auto left = mgo::axisDirection(mgo::ZDirection::Left);

    model.rapid(1, left, 0.0);
    REQUIRE(model.isMotorRunning(1));
    REQUIRE(model.motorSpeed(1) == Approx(10.0));
    model.setRapidAmount(0.5); // (10 times the square root of 64)
    REQUIRE(model.motorSpeed(1) == Approx(80.0));
    // A wavering stick changes nothing
    model.setRapidAmount(0.503);
    REQUIRE(model.motorSpeed(1) == Approx(80.0));
    model.setRapidAmount(1.0);
    REQUIRE(model.motorSpeed(1) == Approx(640.0));
    model.setRapidAmount(0.0);
    REQUIRE(model.motorSpeed(1) == Approx(10.0));
    REQUIRE(model.rapidReleased());
    REQUIRE(runUntilStopped(model));
    model.checkStatus();
    // Back to the speed from before
    REQUIRE(model.motorSpeed(1) == Approx(40.0));
    model.setRapidAmount(1.0);
    REQUIRE(model.motorSpeed(1) == Approx(40.0));

    // The keyboard's are at full speed, whatever the stick does
    model.rapid(1, left);
    REQUIRE(model.motorSpeed(1) == Approx(640.0));
    model.setRapidAmount(0.0);
    REQUIRE(model.motorSpeed(1) == Approx(640.0));
    model.stopAllMotors();
}

TEST_CASE("Model:   a released rapid slows down to a stop, if it can", "[timing]")
{
    SECTION("With deceleration ramping")
    {
        TestConfigReader config({ { "Axis1DecelerationRamping", "true" } });
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(runUntilStopped(model));
        // Nothing to release: the caller stops everything, as for Space
        REQUIRE(!model.rapidReleased());
        model.rapid(1, mgo::axisDirection(mgo::ZDirection::Left));
        // (Long enough to speed up beyond where the ramp starts)
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        model.checkStatus();
        REQUIRE(model.isMotorRunning(1));
        const double released = model.motorPosition(1);
        REQUIRE(model.rapidReleased());
        // It slows down rather than stopping dead
        REQUIRE(model.isMotorRunning(1));
        // and the arrow's release, after Alt's, doesn't stop it dead either
        REQUIRE(model.rapidReleased());
        REQUIRE(model.isMotorRunning(1));
        REQUIRE(runUntilStopped(model));
        REQUIRE(std::abs(model.motorPosition(1) - released) > 0.1);
    }

    SECTION("Without it, it stops at once")
    {
        TestConfigReader config({});
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(runUntilStopped(model));
        model.rapid(1, mgo::axisDirection(mgo::ZDirection::Left));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        REQUIRE(model.rapidReleased());
        REQUIRE(!model.isMotorRunning(1));
    }
}

TEST_CASE("Model:   a ramped stop slows down; stopped again, it stops at once", "[timing]")
{
    TestConfigReader config(
        { { "Axis1DecelerationRamping", "true" }, { "Axis2DecelerationRamping", "true" } });
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    REQUIRE(runUntilStopped(model));
    for (const int axis : { 1, 2 }) {
        INFO("axis " << axis);
        if (axis == 1) {
            model.rapid(1, mgo::axisDirection(mgo::ZDirection::Left));
        } else {
            model.rapid(2, mgo::axisDirection(mgo::XDirection::Inwards));
        }
        // (Long enough to speed up beyond where the ramp starts)
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        REQUIRE(model.isMotorRunning(axis));
        model.stopAxisRamped(axis);
        REQUIRE(model.isMotorRunning(axis));
        // e.g. the key pressed again while it slows down
        model.stopAxisRamped(axis);
        REQUIRE(!model.isMotorRunning(axis)); // (no waiting needed)
        model.stopAllMotors();
    }
}

TEST_CASE("Model:   a taper's backlash take-up doesn't block")
{
    // With backlash compensation, reversing Z first takes up the slack (here
    // 200 steps, at 10mm/min: over a second)
    TestConfigReader config(
        { { "Axis1BacklashCompensationSteps", "200" },
          { "Axis2BacklashCompensationSteps", "200" } });
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.changeMode(mgo::Mode::Taper);
    model.setTaperAngle(45.0);
    model.setMotorSpeed(1, 10.0);
    const auto start = std::chrono::steady_clock::now();
    model.goToPosition(1, 0.05);
    REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(100));
    REQUIRE(model.isMotionSequenceRunning());
    // Updates meanwhile don't take the take-up's end for the end of the cut
    REQUIRE(runUntilStopped(model));
    REQUIRE(model.motorPosition(1) == Approx(0.05));
    REQUIRE(std::abs(model.motorPosition(2)) == Approx(0.05).margin(0.002));
}

namespace {

// A machine for the multi-pass engine whose moves finish when the test says,
// and which logs them
class FakeMultiPassMachine final : public mgo::IMultiPassMachine {
public:
    double cutPosition() const override
    {
        return m_cut;
    }
    bool cutMoving() const override
    {
        return m_cutTarget.has_value();
    }
    void cutMoveTo(double position, double feedFollows) override
    {
        log.push_back(fmt::format("cut {:.6g} at {:.6g}", position, m_cutSpeed));
        if (feedFollows != 0.0) {
            log.back() += fmt::format(" following {:.6g}", feedFollows);
        }
        m_cutTarget = position;
        m_cutFollows = feedFollows;
    }
    double cutSpeed() const override
    {
        return m_cutSpeed;
    }
    void setCutSpeed(double speed) override
    {
        m_cutSpeed = speed;
    }
    double cutMaxSpeed() const override
    {
        return 1'000.0;
    }
    std::string cutThreadTo(double position, const std::vector<double>& revolutionOffsets) override
    {
        m_threadStartChosen.reset();
        if (!threadError.empty()) {
            log.push_back("thread refused");
            return threadError;
        }
        // (The first offered, unless told to take the last, as if it came
        // round first)
        const std::size_t chosen = chooseLastStart ? revolutionOffsets.size() - 1 : 0;
        const double revolutionOffset = revolutionOffsets.at(chosen);
        log.push_back(fmt::format("thread {:.6g}", position));
        if (revolutionOffset != 0.0) {
            log.back() += fmt::format(" +{:.6g} rev", revolutionOffset);
        }
        m_threadStartChosen = chosen;
        m_cutTarget = position;
        m_cutFollows = 0.0;
        return {};
    }
    std::optional<std::size_t> threadStartChosen() const override
    {
        return m_threadStartChosen;
    }
    double feedPosition() const override
    {
        return m_feed;
    }
    bool feedMoving() const override
    {
        return m_feedTarget.has_value();
    }
    void feedMoveTo(double position) override
    {
        log.push_back(fmt::format("feed {:.6g}", position));
        // (A motor stops on the nearest whole step)
        m_feedTarget = feedStep == 0.0 ? position : std::round(position / feedStep) * feedStep;
    }
    double feedStepSize() const override
    {
        return feedStep;
    }
    void retract(std::optional<double> to) override
    {
        if (m_retracted) {
            log.push_back("retract while retracted");
            return;
        }
        if (to) {
            log.push_back(fmt::format("retract to {:.6g}", *to));
            m_retractedBy = *to - m_feed;
        } else {
            log.push_back("retract");
            m_retractedBy = RETRACT;
        }
        m_feedTarget = m_feed + m_retractedBy;
        m_retracted = true;
    }
    void unretract() override
    {
        if (!m_retracted) {
            log.push_back("unretract while not retracted");
            return;
        }
        log.push_back("unretract");
        m_feedTarget = m_feed - m_retractedBy;
        m_retracted = false;
    }
    bool isRetracted() const override
    {
        return m_retracted;
    }
    double indexPosition() const override
    {
        return m_index;
    }
    bool indexMoving() const override
    {
        return m_indexTarget.has_value();
    }
    void indexMoveTo(double position) override
    {
        log.push_back(fmt::format("index {:.6g}", position));
        m_indexTarget = position;
    }
    bool feedReady() override
    {
        if (feedNotReadyAsks > 0) {
            --feedNotReadyAsks;
            return false;
        }
        if (!rebaseFeedTo.empty()) {
            // (As the model re-bases from a scale)
            log.push_back(fmt::format("feed re-based {:.6g}", rebaseFeedTo.front()));
            m_feed = rebaseFeedTo.front();
            rebaseFeedTo.pop_front();
        }
        return true;
    }
    bool cutReady() override
    {
        if (notReadyAsks > 0) {
            --notReadyAsks;
            return false;
        }
        if (rebaseCutTo) {
            // (As the model re-bases from a scale)
            log.push_back(fmt::format("re-based {:.6g}", *rebaseCutTo));
            m_cut = *rebaseCutTo;
            rebaseCutTo.reset();
        }
        return true;
    }

    // Finishes any moves in progress (or, if given, stops the cut short there)
    void finishMoves(std::optional<double> cutStopsAt = std::nullopt)
    {
        if (m_cutTarget) {
            const double from = m_cut;
            m_cut = cutStopsAt.value_or(*m_cutTarget);
            m_cutTarget.reset();
            // (Retracting is relative here, so following while retracted
            // moves where it unretracts to, too)
            m_feed += m_cutFollows * (m_cut - from);
        }
        if (m_feedTarget) {
            m_feed = *m_feedTarget;
            m_feedTarget.reset();
        }
        if (m_indexTarget) {
            m_index = indexStopsAt.value_or(*m_indexTarget);
            m_indexTarget.reset();
        }
    }
    // Updates the multi-pass, finishing each move, until it's paused, finished
    // or stopped (or 100 updates, if it's repeating)
    void run(mgo::MultiPass& mp)
    {
        for (int n = 0; n < 100 && mp.inProgress() && mp.state() != mgo::MultiPass::State::Paused;
             ++n) {
            finishMoves();
            mp.update();
        }
    }

    static constexpr double RETRACT = 2.0;
    std::vector<std::string> log;
    double m_cut { 0.0 };
    double m_feed { 5.0 };
    double m_cutSpeed { 40.0 };
    bool m_retracted { false };
    // How far the last retract moved (relative, as following moves it too)
    double m_retractedBy { 0.0 };
    // If set, cutThreadTo() refuses with this
    std::string threadError;
    // Whether cutThreadTo() starts at the last of the starts offered, rather
    // than the first
    bool chooseLastStart { false };
    // The feed axis's step size (0 to move anywhere)
    double feedStep { 0.0 };
    double m_index { 0.0 };
    // If set, the index axis stops here, rather than where it was sent
    std::optional<double> indexStopsAt;
    // How many more times cutReady() says no (e.g. a scale still settling)
    int notReadyAsks { 0 };
    // If set, once cutReady() says yes, the cut axis's position is set to
    // this (e.g. re-based from a scale)
    std::optional<double> rebaseCutTo;
    // The same for the feed axis: how many more times feedReady() says no,
    // and where each time it says yes sets the feed axis to, in turn
    int feedNotReadyAsks { 0 };
    std::deque<double> rebaseFeedTo;

private:
    std::optional<double> m_cutTarget;
    double m_cutFollows { 0.0 };
    std::optional<std::size_t> m_threadStartChosen;
    std::optional<double> m_feedTarget;
    std::optional<double> m_indexTarget;
};

using Log = std::vector<std::string>;

mgo::MultiPassPlan basicPlan()
{
    mgo::MultiPassPlan plan;
    plan.cutStart = 0.0;
    plan.cutEnd = -10.0;
    plan.feedStart = 5.0;
    plan.feedEnd = 4.75;
    plan.feedPerPass = 0.1;
    return plan;
}

} // end anonymous namespace

TEST_CASE("MultiPass: cuts, returns and steps over until the end")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    REQUIRE(mp.start(basicPlan()).empty());
    // The first pass is a step in from the start (where the tool touched the
    // work)
    REQUIRE(mp.state() == mgo::MultiPass::State::Feeding);
    REQUIRE(mp.pass() == 1);
    // 0.25 in steps of 0.1: three passes, the last step smaller
    REQUIRE(mp.totalPasses() == 3);
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(!mp.inProgress());
    REQUIRE(mp.pass() == 3);
    REQUIRE(mp.fed() == Approx(0.25));
    REQUIRE(mp.message().empty());
    // (Cuts at the cut speed; returns at full speed)
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "cut -10 at 40",
                 "cut 0 at 1000",
                 "feed 4.8",
                 "cut -10 at 40",
                 "cut 0 at 1000",
                 "feed 4.75",
                 "cut -10 at 40",
                 "cut 0 at 1000" });
    REQUIRE(machine.cutSpeed() == Approx(40.0));
    REQUIRE(machine.feedPosition() == Approx(4.75));

    // It can be started again (e.g. for another part), from the start
    machine.m_feed = 5.0;
    REQUIRE(mp.start(basicPlan()).empty());
}

TEST_CASE("MultiPass: a speed set during a cut is used for the next")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    REQUIRE(mp.start(basicPlan()).empty());
    machine.finishMoves();
    mp.update();
    REQUIRE(machine.log.back() == "cut -10 at 40");
    machine.setCutSpeed(25.0);
    machine.run(mp);
    REQUIRE(machine.log.at(4) == "cut -10 at 25");
    REQUIRE(machine.cutSpeed() == Approx(25.0));
}

TEST_CASE("MultiPass: stepping over outwards, and in one pass")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedEnd = 5.2; // (e.g. boring)
    REQUIRE(mp.start(plan).empty());
    REQUIRE(mp.totalPasses() == 2);
    machine.run(mp);
    REQUIRE(machine.log.at(0) == "feed 5.1");
    REQUIRE(machine.log.at(3) == "feed 5.2");
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);

    // If the feed's start and end are the same, it's a single pass, at the
    // start
    machine.log.clear();
    machine.m_feed = 5.0;
    plan.feedEnd = 5.0;
    REQUIRE(mp.start(plan).empty());
    REQUIRE(mp.totalPasses() == 1);
    machine.run(mp);
    REQUIRE(machine.log == Log { "cut -10 at 40", "cut 0 at 1000" });
}

TEST_CASE("MultiPass: retracting between passes")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedEnd = 4.8;
    plan.retract = true;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    // (Unretracted at the end, so the feed axis shows the final position)
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "cut -10 at 40",
                 "retract",
                 "cut 0 at 1000",
                 "unretract",
                 "feed 4.8",
                 "cut -10 at 40",
                 "retract",
                 "cut 0 at 1000",
                 "unretract" });
    REQUIRE(!machine.isRetracted());
    REQUIRE(machine.feedPosition() == Approx(4.8));
}

TEST_CASE("MultiPass: retracting to a position")
{
    // e.g. just clear of the work's surface at the start (5 here, with the
    // feed going in towards 4.8, so out is up)
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedEnd = 4.8;
    plan.retract = true;
    plan.retractTo = 5.25;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    // The same position for every pass, however deep
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "cut -10 at 40",
                 "retract to 5.25",
                 "cut 0 at 1000",
                 "unretract",
                 "feed 4.8",
                 "cut -10 at 40",
                 "retract to 5.25",
                 "cut 0 at 1000",
                 "unretract" });
    REQUIRE(!machine.isRetracted());
    REQUIRE(machine.feedPosition() == Approx(4.8));
}

TEST_CASE("MultiPass: retracting only on the last passes")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedEnd = 4.6; // (four passes)
    plan.retract = true;
    plan.retractLastPasses = 2;
    REQUIRE(mp.start(plan).empty());
    REQUIRE(mp.totalPasses() == 4);
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    // The roughing passes return without retracting; the last two retract
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "cut -10 at 40",
                 "cut 0 at 1000",
                 "feed 4.8",
                 "cut -10 at 40",
                 "cut 0 at 1000",
                 "feed 4.7",
                 "cut -10 at 40",
                 "retract",
                 "cut 0 at 1000",
                 "unretract",
                 "feed 4.6",
                 "cut -10 at 40",
                 "retract",
                 "cut 0 at 1000",
                 "unretract" });
    REQUIRE(!machine.isRetracted());
    REQUIRE(machine.feedPosition() == Approx(4.6));

    // Fewer passes than that: they all retract
    machine.log.clear();
    machine.m_feed = 5.0;
    plan.feedEnd = 4.9;
    plan.retractLastPasses = 3;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(
        machine.log
        == Log { "feed 4.9", "cut -10 at 40", "retract", "cut 0 at 1000", "unretract" });

    // A nudge in while paused can make fewer passes: the count is worked out
    // again for each pass
    machine.log.clear();
    machine.m_feed = 5.0;
    plan.feedEnd = 4.6;
    plan.retractLastPasses = 2;
    plan.pause = true;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    REQUIRE(machine.log == Log { "feed 4.9", "cut -10 at 40", "cut 0 at 1000" });
    machine.m_feed = 4.8; // (nudged in by 0.1: the next pass is at 4.7, of three)
    mp.continueAfterPause();
    REQUIRE(mp.totalPasses() == 3);
    machine.run(mp);
    REQUIRE(machine.log.at(3) == "feed 4.7");
    REQUIRE(machine.log.at(5) == "retract");

    // Repeating the same cut until stopped: there's no last pass, so every
    // pass retracts
    machine.log.clear();
    mp.stop("stopped");
    machine.finishMoves();
    if (machine.isRetracted()) {
        machine.unretract();
        machine.finishMoves();
    }
    machine.m_cut = 0.0;
    machine.m_feed = 5.0;
    machine.log.clear();
    plan.feedPerPass = 0.0;
    plan.pause = false;
    REQUIRE(mp.start(plan).empty());
    machine.finishMoves();
    mp.update();
    REQUIRE(machine.log == Log { "cut -10 at 40", "retract" });
    mp.stop("stopped");

    // Not negative, nor when threading
    machine.finishMoves();
    machine.unretract();
    machine.finishMoves();
    machine.m_cut = 0.0;
    plan = basicPlan();
    plan.retract = true;
    plan.retractLastPasses = -1;
    REQUIRE(!mp.start(plan).empty());
}

TEST_CASE("MultiPass: pausing between passes")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.pause = true;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    REQUIRE(mp.inProgress());
    REQUIRE(mp.nextFeed() == Approx(0.1));
    // Nothing happens until it's continued
    mp.update();
    REQUIRE(machine.log.size() == 3);
    mp.continueAfterPause();
    REQUIRE(mp.pass() == 2);
    REQUIRE(machine.log.back() == "feed 4.8");
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    REQUIRE(mp.nextFeed() == Approx(0.05)); // (the last step: smaller, to end at 4.75)
    mp.continueAfterPause();
    machine.run(mp);
    // (No pause after the last pass)
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
}

TEST_CASE("MultiPass: the cut axis re-based while paused moves to the pass's start first")
{
    // e.g. the mill's X, re-based from its scale at a pause after losing
    // steps: the motor's position no longer says it's at the start
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.pause = true;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    machine.log.clear();
    machine.m_cut = 0.12;
    mp.continueAfterPause();
    machine.run(mp);
    // Back to the start (at full speed, clear of the work), then the cut,
    // which still ends at the cut's end, and the return to the start
    REQUIRE(machine.log == Log { "feed 4.8", "cut 0 at 1000", "cut -10 at 40", "cut 0 at 1000" });
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
}

TEST_CASE("MultiPass: each cut waits until the cut axis is ready, paused or not")
{
    // e.g. the model waiting for the cut axis's scale to settle after the
    // return, then re-basing it
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    machine.notReadyAsks = 2;
    REQUIRE(mp.start(basicPlan()).empty());
    machine.finishMoves();
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::Settling);
    REQUIRE(machine.log == Log { "feed 4.9" });
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::Settling);
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::Cutting);
    // The next pass finds the cut axis 0.12 off the start once it's ready, so
    // moves it there first
    machine.rebaseCutTo = 0.12;
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "cut -10 at 40",
                 "cut 0 at 1000",
                 "feed 4.8",
                 "re-based 0.12",
                 "cut 0 at 1000",
                 "cut -10 at 40",
                 "cut 0 at 1000",
                 "feed 4.75",
                 "cut -10 at 40",
                 "cut 0 at 1000" });
    // Stopping while it waits
    machine.log.clear();
    machine.notReadyAsks = 1;
    machine.m_feed = 5.0;
    REQUIRE(mp.start(basicPlan()).empty());
    machine.finishMoves();
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::Settling);
    mp.stop("stopped");
    REQUIRE(!mp.inProgress());
}

TEST_CASE("MultiPass: each pass waits until the feed axis is ready, feeding again if need be")
{
    // e.g. the model waiting for the feed axis's scale to settle after the
    // feed, then re-basing it (X on the lathe)
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    machine.feedNotReadyAsks = 2;
    REQUIRE(mp.start(basicPlan()).empty());
    machine.finishMoves();
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::FeedSettling);
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::FeedSettling);
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::Cutting);
    // The next pass's feed is found short once re-based: it feeds again,
    // and the re-base then finds it there
    machine.rebaseFeedTo = { 4.81, 4.8 };
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "cut -10 at 40",
                 "cut 0 at 1000",
                 "feed 4.8",
                 "feed re-based 4.81",
                 "feed 4.8",
                 "feed re-based 4.8",
                 "cut -10 at 40",
                 "cut 0 at 1000",
                 "feed 4.75",
                 "cut -10 at 40",
                 "cut 0 at 1000" });

    // Never there: after MAX_FEED_CORRECTIONS feeds again, the passes stop,
    // rather than cut at the wrong depth
    machine.log.clear();
    machine.m_feed = 5.0;
    machine.rebaseFeedTo = { 4.91, 4.91, 4.91, 4.91 };
    REQUIRE(mp.start(basicPlan()).empty());
    machine.run(mp);
    REQUIRE(!mp.inProgress());
    REQUIRE(mp.message().find("depth") != std::string::npos);
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "feed re-based 4.91",
                 "feed 4.9",
                 "feed re-based 4.91",
                 "feed 4.9",
                 "feed re-based 4.91",
                 "feed 4.9",
                 "feed re-based 4.91" });
}

TEST_CASE("MultiPass: asking for a pause before the next pass")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan(); // (not pausing)
    plan.feedEnd = 4.7;
    // (Not before it's started)
    mp.togglePauseRequest();
    REQUIRE(!mp.pauseRequested());
    REQUIRE(mp.start(plan).empty());
    REQUIRE(mp.totalPasses() == 3);
    REQUIRE(mp.state() == mgo::MultiPass::State::Feeding);
    // Asked during the first pass, it pauses after it, once
    mp.togglePauseRequest();
    REQUIRE(mp.pauseRequested());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    REQUIRE(mp.pass() == 1);
    REQUIRE(!mp.pauseRequested());
    // (Not while paused)
    mp.togglePauseRequest();
    REQUIRE(!mp.pauseRequested());
    mp.continueAfterPause();
    REQUIRE(mp.pass() == 2);
    // Asked and cancelled: no pause
    mp.togglePauseRequest();
    mp.togglePauseRequest();
    REQUIRE(!mp.pauseRequested());
    for (int n = 0; n < 100 && mp.pass() == 2; ++n) {
        machine.finishMoves();
        mp.update();
        REQUIRE(mp.state() != mgo::MultiPass::State::Paused);
    }
    REQUIRE(mp.pass() == 3);
    // Asked during the last pass: it just finishes
    mp.togglePauseRequest();
    REQUIRE(mp.pauseRequested());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(!mp.pauseRequested());
}

TEST_CASE("MultiPass: a pause request does nothing if pausing anyway")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.pause = true;
    REQUIRE(mp.start(plan).empty());
    mp.togglePauseRequest();
    REQUIRE(!mp.pauseRequested());
}

TEST_CASE("MultiPass: correcting a taper, the feed axis follows each cut and back")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedEnd = 4.8; // (two passes)
    plan.feedCorrection = 0.01;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "cut -10 at 40 following 0.01",
                 "cut 0 at 1000 following 0.01",
                 "feed 4.8",
                 "cut -10 at 40 following 0.01",
                 "cut 0 at 1000 following 0.01" });
    // (Back where the last cut started)
    REQUIRE(machine.feedPosition() == Approx(4.8));
}

TEST_CASE("MultiPass: correcting a taper, with a retract")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedEnd = 4.8;
    plan.feedCorrection = -0.01;
    plan.retract = true;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "cut -10 at 40 following -0.01",
                 "retract",
                 "cut 0 at 1000 following -0.01",
                 "unretract",
                 "feed 4.8",
                 "cut -10 at 40 following -0.01",
                 "retract",
                 "cut 0 at 1000 following -0.01",
                 "unretract" });
    REQUIRE(machine.feedPosition() == Approx(4.8));
}

TEST_CASE("MultiPass: no taper correction with a manual feed")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedManual = true;
    plan.feedCorrection = 0.01;
    REQUIRE(!mp.start(plan).empty());
}

TEST_CASE("MultiPass: a manual feed pauses for the user each pass")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedManual = true;
    plan.feedStart = 0.0;
    plan.feedEnd = 0.25;
    machine.m_feed = 99.0; // (not used: there's no feed motor)
    REQUIRE(mp.start(plan).empty());
    // (Paused first, for the user to feed in for the first pass)
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    REQUIRE(mp.pass() == 0);
    REQUIRE(mp.totalPasses() == 3);
    for (const double feed : { 0.1, 0.1, 0.05 }) {
        machine.run(mp);
        REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
        REQUIRE(mp.nextFeed() == Approx(feed));
        mp.continueAfterPause();
    }
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(mp.fed() == Approx(0.25));
    for (const auto& entry : machine.log) {
        REQUIRE(entry.starts_with("cut"));
    }

    // (Retracting needs a motorised feed)
    plan.retract = true;
    REQUIRE(!mp.start(plan).empty());
}

TEST_CASE("MultiPass: zero step-over repeats the same cut until stopped")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedPerPass = 0.0;
    REQUIRE(mp.start(plan).empty());
    REQUIRE(mp.totalPasses() == 0);
    machine.run(mp);
    REQUIRE(mp.inProgress());
    REQUIRE(mp.pass() > 10);
    for (const auto& entry : machine.log) {
        REQUIRE(entry.starts_with("cut"));
    }
    mp.stop("stopped");
    REQUIRE(mp.state() == mgo::MultiPass::State::Idle);
    REQUIRE(mp.message() == "stopped");
    // (Updates do nothing now)
    const auto moves = machine.log.size();
    machine.run(mp);
    REQUIRE(machine.log.size() == moves);
}

TEST_CASE("MultiPass: won't start unless ready")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();

    machine.m_cut = 1.0;
    REQUIRE(!mp.start(plan).empty()); // (not at the start)
    machine.m_cut = 0.0;
    machine.m_feed = 4.0;
    REQUIRE(!mp.start(plan).empty());
    machine.m_feed = 5.0;
    machine.m_retracted = true;
    REQUIRE(!mp.start(plan).empty());
    machine.m_retracted = false;
    plan.cutEnd = plan.cutStart;
    REQUIRE(!mp.start(plan).empty());
    plan = basicPlan();
    plan.feedPerPass = -0.1;
    REQUIRE(!mp.start(plan).empty());
    REQUIRE(mp.state() == mgo::MultiPass::State::Idle);
    REQUIRE(machine.log.empty());

    REQUIRE(mp.start(basicPlan()).empty());
    REQUIRE(!mp.start(basicPlan()).empty()); // (already running)
}

TEST_CASE("MultiPass: stops if a move stops short")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    REQUIRE(mp.start(basicPlan()).empty());
    machine.finishMoves(); // (the first feed in)
    mp.update();
    machine.finishMoves(-6.0);
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::Idle);
    REQUIRE(!mp.message().empty());
    REQUIRE(machine.log.size() == 2); // (no return)
}

TEST_CASE("MultiPass: an end that isn't a whole number of steps")
{
    // e.g. M8's depth (0.7668 mm) with X's steps of 1/2400 mm (1840.3 of
    // them): the last feed stops on the nearest step, 0.3 of a step short
    FakeMultiPassMachine machine;
    machine.feedStep = 1.0 / 2'400.0;
    machine.m_feed = 5.0 - 2'000 * machine.feedStep; // (on a step)
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedStart = machine.m_feed;
    plan.feedEnd = plan.feedStart - 0.7668;
    plan.feedPerPass = 0.05;
    REQUIRE(mp.start(plan).empty());
    REQUIRE(mp.totalPasses() == 16);
    machine.run(mp);
    INFO(mp.message());
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(mp.pass() == 16);
    REQUIRE(machine.feedPosition() == Approx(plan.feedEnd).margin(machine.feedStep / 2.0));
}

namespace {

mgo::MultiPassPlan threadingPlan()
{
    auto plan = basicPlan();
    plan.cut = mgo::MultiPassCut::Thread;
    plan.retract = true;
    return plan;
}

} // end anonymous namespace

TEST_CASE("MultiPass: threading, each cut is a threading pass")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    REQUIRE(mp.start(threadingPlan()).empty());
    REQUIRE(mp.totalPasses() == 3);
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    // (The returns are plain moves at full speed, retracted)
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "thread -10",
                 "retract",
                 "cut 0 at 1000",
                 "unretract",
                 "feed 4.8",
                 "thread -10",
                 "retract",
                 "cut 0 at 1000",
                 "unretract",
                 "feed 4.75",
                 "thread -10",
                 "retract",
                 "cut 0 at 1000",
                 "unretract" });
    REQUIRE(machine.feedPosition() == Approx(4.75));
    REQUIRE(!machine.isRetracted());
}

TEST_CASE("MultiPass: a constant area per pass")
{
    // Pass n goes in to 0.2 x sqrt(n) (0.2, 0.283, 0.346, 0.4...), but at
    // least 0.05 more each time, to 0.5 in all
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedEnd = 4.5;
    plan.feedPerPass = 0.2;
    plan.constantArea = true;
    plan.feedMinimum = 0.05;
    // (0.2, 0.2828, 0.3464, 0.4, then 0.45 (the minimum: 0.2 x sqrt(5) is
    // only 0.447), and 0.5)
    const int expected = 6;
    REQUIRE(mgo::multiPassCount({ 0.0, -10.0, 5.0, 4.5 }, 0.2, true, 0.05) == expected);
    REQUIRE(mp.start(plan).empty());
    REQUIRE(mp.totalPasses() == expected);
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(mp.pass() == expected);
    std::vector<std::string> feeds;
    for (const auto& entry : machine.log) {
        if (entry.starts_with("feed")) {
            feeds.push_back(entry);
        }
    }
    REQUIRE(
        feeds
        == Log { "feed 4.8", "feed 4.71716", "feed 4.65359", "feed 4.6", "feed 4.55", "feed 4.5" });

    // Without a minimum, it won't start (the passes could get ever smaller)
    machine.m_feed = 5.0;
    plan.feedMinimum = 0.0;
    REQUIRE(!mp.start(plan).empty());
}

TEST_CASE("MultiPass: a constant area per pass, nudged in while paused")
{
    // A nudge deeper than the next pass would go: the next goes at least the
    // minimum further
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.feedEnd = 4.5;
    plan.feedPerPass = 0.2;
    plan.constantArea = true;
    plan.feedMinimum = 0.05;
    plan.pause = true;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    REQUIRE(machine.feedPosition() == Approx(4.8));
    machine.m_feed = 4.7; // (0.3 in: deeper than pass 2's 0.283)
    REQUIRE(mp.nextFeed() == Approx(0.05));
    mp.continueAfterPause();
    REQUIRE(machine.log.back() == "feed 4.65");
}

TEST_CASE("MultiPass: a compound infeed moves each cut's start along")
{
    // Z moves along by 0.5 per mm X goes in (in the cut's direction, so
    // negative here), at full speed before each cut, and returns there. The
    // end stays put
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = threadingPlan();
    plan.feedEnd = 4.8;
    plan.cutShiftPerFeed = -0.5;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "cut -0.05 at 1000",
                 "thread -10",
                 "retract",
                 "cut -0.05 at 1000",
                 "unretract",
                 "feed 4.8",
                 "cut -0.1 at 1000",
                 "thread -10",
                 "retract",
                 "cut -0.1 at 1000",
                 "unretract" });
    // (The cut's speed is kept)
    REQUIRE(machine.cutSpeed() == Approx(40.0));
    REQUIRE(mp.passCutStart() == Approx(-0.1));
}

TEST_CASE("MultiPass: stopping after a pass")
{
    // Asked during a cut: the cut finishes, then it retracts and returns as
    // usual, and stops there, still retracted (clear of the work)
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    REQUIRE(mp.start(threadingPlan()).empty());
    machine.finishMoves(); // (the first feed in)
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::Cutting);
    mp.stopAfterPass("lost pulses");
    REQUIRE(mp.inProgress());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Idle);
    REQUIRE(mp.message() == "lost pulses");
    REQUIRE(machine.log == Log { "feed 4.9", "thread -10", "retract", "cut 0 at 1000" });
    REQUIRE(machine.isRetracted());

    // Paused (or before a cut starts): at once
    machine.finishMoves();
    machine.unretract();
    machine.finishMoves();
    machine.m_feed = 5.0;
    auto plan = threadingPlan();
    plan.pause = true;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    mp.stopAfterPass("lost pulses");
    REQUIRE(mp.state() == mgo::MultiPass::State::Idle);
    REQUIRE(mp.message() == "lost pulses");

    // Starting again forgets it
    machine.m_feed = 5.0;
    machine.log.clear();
    REQUIRE(mp.start(threadingPlan()).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
}

TEST_CASE("MultiPass: no compound infeed with a taper correction")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.cutShiftPerFeed = -0.5;
    plan.feedCorrection = 0.01;
    REQUIRE(!mp.start(plan).empty());
}

TEST_CASE("MultiPass: threading needs a retract, a motorised feed and no taper correction")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = threadingPlan();
    plan.retract = false;
    REQUIRE(!mp.start(plan).empty());
    plan = threadingPlan();
    plan.retract = false;
    plan.feedManual = true;
    REQUIRE(!mp.start(plan).empty());
    plan = threadingPlan();
    plan.feedCorrection = 0.01;
    REQUIRE(!mp.start(plan).empty());
    // (Every pass retracts)
    plan = threadingPlan();
    plan.retractLastPasses = 2;
    REQUIRE(!mp.start(plan).empty());
    REQUIRE(mp.state() == mgo::MultiPass::State::Idle);
    REQUIRE(machine.log.empty());
}

TEST_CASE("MultiPass: threading stops if a pass can't start")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    REQUIRE(mp.start(threadingPlan()).empty());
    machine.finishMoves(); // (the first feed in)
    machine.threadError = "Start the spindle before threading";
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::Idle);
    REQUIRE(mp.message() == "Start the spindle before threading");
    REQUIRE(machine.log == Log { "feed 4.9", "thread refused" });

    // With a step-over of zero, the first pass starts at once, so start()
    // says why it didn't
    machine.m_feed = 5.0;
    machine.log.clear();
    auto plan = threadingPlan();
    plan.feedPerPass = 0.0;
    REQUIRE(mp.start(plan) == "Start the spindle before threading");
    REQUIRE(!mp.inProgress());
}

TEST_CASE("MultiPass: threading, repeating the last pass with a step-over of zero and a pause")
{
    // e.g. carrying on past the thread's depth until the nut fits: each pass
    // is at the start's X, which may be nudged in while paused
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = threadingPlan();
    plan.feedPerPass = 0.0;
    plan.pause = true;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    machine.m_feed = 4.98; // (nudged in)
    mp.continueAfterPause();
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    REQUIRE(
        machine.log
        == Log { "thread -10",
                 "retract",
                 "cut 0 at 1000",
                 "unretract",
                 "thread -10",
                 "retract",
                 "cut 0 at 1000",
                 "unretract" });
}

TEST_CASE("MultiPass: several starts, each cut before feeding in")
{
    // e.g. a three-start thread: every start is cut at each depth, each a
    // third of a revolution further round
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = threadingPlan();
    plan.feedEnd = 4.9;
    plan.starts = 3;
    REQUIRE(mp.start(plan).empty());
    REQUIRE(mp.totalPasses() == 1);
    REQUIRE(mp.startNumber() == 1);
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "thread -10",
                 "retract",
                 "cut 0 at 1000",
                 "unretract",
                 "thread -10 +0.333333 rev",
                 "retract",
                 "cut 0 at 1000",
                 "unretract",
                 "thread -10 +0.666667 rev",
                 "retract",
                 "cut 0 at 1000",
                 "unretract" });
}

TEST_CASE("MultiPass: knurling, each start cut there and back")
{
    // Both ways are threading passes with the tool in (the way back cuts the
    // other hand), so there's no retract and no return
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.cut = mgo::MultiPassCut::Thread;
    plan.feedEnd = 4.8;
    plan.starts = 2;
    plan.cutBack = true;
    REQUIRE(mp.start(plan).empty());
    REQUIRE(mp.totalPasses() == 2);
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(
        machine.log
        == Log { "feed 4.9",
                 "thread -10",
                 "thread 0",
                 "thread -10 +0.5 rev",
                 "thread 0 +0.5 rev",
                 "feed 4.8",
                 "thread -10",
                 "thread 0",
                 "thread -10 +0.5 rev",
                 "thread 0 +0.5 rev" });
    REQUIRE(machine.cutPosition() == Approx(0.0));
    REQUIRE(!machine.isRetracted());
}

TEST_CASE("MultiPass: knurling, the starts in whichever order they come round")
{
    // Here, the last start offered comes round first each time: every pass
    // still cuts every start there and every start back, once each
    FakeMultiPassMachine machine;
    machine.chooseLastStart = true;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.cut = mgo::MultiPassCut::Thread;
    plan.feedEnd = 4.8;
    plan.starts = 3;
    plan.cutBack = true;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    const Log onePass { "thread -10 +0.666667 rev",
                        "thread 0 +0.666667 rev",
                        "thread -10 +0.333333 rev",
                        "thread 0 +0.333333 rev",
                        "thread -10",
                        "thread 0" };
    Log expected { "feed 4.9" };
    expected.insert(expected.end(), onePass.begin(), onePass.end());
    expected.push_back("feed 4.8");
    expected.insert(expected.end(), onePass.begin(), onePass.end());
    REQUIRE(machine.log == expected);
}

TEST_CASE("MultiPass: knurling, a pause is between passes, not starts")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.cut = mgo::MultiPassCut::Thread;
    plan.feedEnd = 4.8;
    plan.starts = 2;
    plan.cutBack = true;
    plan.pause = true;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    REQUIRE(mp.pass() == 1);
    REQUIRE(machine.log.size() == 5); // (the feed, then both starts there and back)
    mp.continueAfterPause();
    REQUIRE(mp.startNumber() == 1);
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
}

TEST_CASE("MultiPass: knurling stopped after a pass ends once back at the start")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.cut = mgo::MultiPassCut::Thread;
    plan.starts = 2;
    plan.cutBack = true;
    REQUIRE(mp.start(plan).empty());
    machine.finishMoves();
    mp.update(); // (fed in: the cut starts)
    machine.finishMoves();
    mp.update(); // (the cut back starts)
    REQUIRE(mp.state() == mgo::MultiPass::State::CuttingBack);
    mp.stopAfterPass("swarf");
    REQUIRE(mp.inProgress());
    machine.finishMoves();
    mp.update();
    REQUIRE(!mp.inProgress());
    REQUIRE(mp.message() == "swarf");
    REQUIRE(machine.cutPosition() == Approx(0.0));
    // (Not the second start)
    REQUIRE(machine.log == Log { "feed 4.9", "thread -10", "thread 0" });
}

TEST_CASE("MultiPass: knurling stops if a cut back stops short")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.cut = mgo::MultiPassCut::Thread;
    plan.cutBack = true;
    REQUIRE(mp.start(plan).empty());
    machine.finishMoves();
    mp.update();
    machine.finishMoves();
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::CuttingBack);
    machine.finishMoves(-4.0);
    mp.update();
    REQUIRE(!mp.inProgress());
    REQUIRE(!mp.message().empty());
}

TEST_CASE("MultiPass: several starts and cutting back need threading, and no retract")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.starts = 2;
    REQUIRE(!mp.start(plan).empty());
    plan.starts = 1;
    plan.cutBack = true;
    REQUIRE(!mp.start(plan).empty());
    plan = threadingPlan();
    plan.starts = 0;
    REQUIRE(!mp.start(plan).empty());
    plan.starts = 1;
    plan.cutBack = true;
    // (Threading plans retract; cutting back, the tool stays in)
    REQUIRE(!mp.start(plan).empty());
    plan.retract = false;
    REQUIRE(mp.start(plan).empty());
}

TEST_CASE("Knurling: the lead, the angle for a spindle speed, and the starts for a spacing")
{
    // At 45 degrees, the lead is the circumference
    REQUIRE(mgo::knurlLeadMm(10.0, 45.0) == Approx(M_PI * 10.0));
    // Steeper (further from the axis), it's shorter
    REQUIRE(mgo::knurlLeadMm(10.0, 60.0) == Approx(M_PI * 10.0 / std::sqrt(3.0)));

    // The first knurl on the machine: Ø 17.5, with the spindle at 70 rpm and
    // Z at up to 800 mm/min. 79 degrees is the least it can follow (78 would
    // need the spindle at 68 rpm or less)
    REQUIRE(mgo::knurlHelixAngleForSpindle(17.5, 800.0, 70.0) == Approx(79.0));
    REQUIRE(800.0 / mgo::knurlLeadMm(17.5, 79.0) >= 70.0);
    REQUIRE(800.0 / mgo::knurlLeadMm(17.5, 78.0) < 70.0);
    // Slow enough, it's shallow; never 90 degrees or more
    REQUIRE(mgo::knurlHelixAngleForSpindle(10.0, 800.0, 5.0) == Approx(12.0));
    REQUIRE(mgo::knurlHelixAngleForSpindle(100.0, 800.0, 1'000.0) == Approx(89.0));

    // Across the grooves, they're much closer than round the work: there, 16
    // starts at 80 degrees were 3.4 mm apart round it, but 0.6 mm across
    REQUIRE(mgo::knurlSpacingAcrossMm(17.5, 80.0, 16) == Approx(0.597).margin(0.001));
    // For sharp diamonds 0.2 mm deep with a 90 degree tool: 0.4 mm apart
    REQUIRE(mgo::knurlStartsForSpacing(17.5, 79.0, 0.4) == 26);
    REQUIRE(mgo::knurlStartsForSpacing(1.0, 89.0, 1.0) == 1);
}

TEST_CASE("Model:   a multi-pass from Mem 1 to Mem 2")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 200.0);
    model.setMotorSpeed(2, 100.0);
    // Mem 1: the start, where the tool is now (Z 0, X 0). Mem 2: Z 0.2, X 0.025
    model.storePosition(1, 0.0);
    model.storePosition(2, 0.0);
    model.selectNextMemorySlot();
    model.storePosition(1, 0.2);
    model.storePosition(2, 0.025);
    model.selectPreviousMemorySlot();

    model.changeMode(mgo::Mode::MultiPass);
    // (From Mem 1 to Mem 2)
    REQUIRE(model
                .setMultiPassSetup(
                    { .startMemory = 0,
                      .cutEndMemory = 1,
                      .feedEndMemory = 1,
                      .feedPerPass = 0.01,
                      .pause = false,
                      .retract = true })
                .empty());
    // Keys which would move an axis aren't allowed while it runs
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::a, model));
    model.multiPassGo();
    REQUIRE(model.getWarning().empty());
    REQUIRE(model.multiPass().inProgress());
    REQUIRE(model.multiPass().totalPasses() == 3);
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::a, model));
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::r, model));
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::SPACE, model));
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::EQUALS, model));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (model.multiPass().inProgress()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        model.checkStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(model.multiPass().pass() == 3);
    REQUIRE(model.motorPosition(1) == Approx(0.0).margin(0.0001));
    REQUIRE(model.motorPosition(2) == Approx(0.025).margin(0.0001));
    REQUIRE(!model.getIsAxis2Retracted());
    REQUIRE(model.motorSpeed(1) == Approx(200.0));
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::a, model));
}

TEST_CASE("Model:   a multi-pass whose X end isn't a whole number of steps")
{
    // (X's steps are 1 um here: 16.6 of them)
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 200.0);
    model.setMotorSpeed(2, 100.0);
    model.changeMode(mgo::Mode::MultiPass);
    REQUIRE(model
                .setMultiPassSetup(
                    { .cutDistance = 0.1,
                      .feedInfeed = 0.0166,
                      .feedPerPass = 0.01,
                      .pause = false,
                      .retract = false })
                .empty());
    model.multiPassGo();
    REQUIRE(model.multiPass().totalPasses() == 2);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (model.multiPass().inProgress()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        model.checkStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    INFO(model.multiPass().message());
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(model.getWarning().empty());
}

namespace {

// Runs a two-pass multi-pass (Z 0 to 0.2, X 0 to 0.02) with a (large) taper
// correction, checking X is shown as not moving during each cut and return
// while it actually follows Z
void runCorrectedMultiPass(bool retract)
{
    TestConfigReader config({ { "TaperCorrection", "5" } });
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 200.0);
    model.setMotorSpeed(2, 100.0);
    model.changeMode(mgo::Mode::MultiPass);
    REQUIRE(model
                .setMultiPassSetup(
                    { .cutDistance = 0.2,
                      .feedInfeed = 0.02,
                      .feedPerPass = 0.01,
                      .pause = false,
                      .retract = retract })
                .empty());
    const double xEnd = model.getMultiPassRange().feedEnd;
    model.multiPassGo();
    REQUIRE(model.getWarning().empty());
    REQUIRE(model.multiPass().totalPasses() == 2);
    REQUIRE(model.multiPass().plan().feedCorrection == Approx(std::tan(5.0 * M_PI / 180.0)));

    // (The tan of 5 degrees: about 0.0175 of X for 0.2 of Z)
    double mostCorrected = 0.0;
    double mostShownMoved = 0.0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (model.multiPass().inProgress()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        model.checkStatus();
        const auto state = model.multiPass().state();
        if ((state == mgo::MultiPass::State::Cutting || state == mgo::MultiPass::State::Returning)
            && !model.getIsAxis2Retracted()) {
            // Where this pass cuts: halfway in, then xEnd
            const double passX = model.multiPass().pass() == 1 ? xEnd / 2.0 : xEnd;
            mostShownMoved = std::max(mostShownMoved, std::abs(model.getAxis2Position() - passX));
            mostCorrected = std::max(
                mostCorrected, std::abs(model.motorPosition(2) - model.getAxis2Position()));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(mostCorrected > 0.01);
    REQUIRE(mostShownMoved < 0.002);
    // Back where the last cut started, with nothing left over
    REQUIRE(model.motorPosition(1) == Approx(0.0).margin(0.0001));
    REQUIRE(model.motorPosition(2) == Approx(xEnd).margin(0.0001));
    REQUIRE(model.getAxis2Position() == model.motorPosition(2));
    REQUIRE(!model.getIsAxis2Retracted());
    REQUIRE(model.motorSpeed(2) == Approx(100.0));
}

} // end anonymous namespace

TEST_CASE("Model:   a multi-pass correcting a taper")
{
    runCorrectedMultiPass(false);
}

TEST_CASE("Model:   a multi-pass correcting a taper, retracting")
{
    runCorrectedMultiPass(true);
}

TEST_CASE("Model:   stopping a multi-pass")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 20.0);
    // (X slow, so its first feed, of 0.01 mm, takes long enough (0.6 s) to
    // still be moving when checked below, even if this thread isn't run for
    // a few ms, as happens on a busy Linux desktop)
    model.setMotorSpeed(2, 1.0);
    model.storePosition(1, 0.0);
    model.storePosition(2, 0.0);
    model.selectNextMemorySlot();
    model.storePosition(1, 1.0);
    model.storePosition(2, 0.1);
    model.selectPreviousMemorySlot();
    model.changeMode(mgo::Mode::MultiPass);
    REQUIRE(
        model
            .setMultiPassSetup(
                { .startMemory = 0, .cutEndMemory = 1, .feedEndMemory = 1, .feedPerPass = 0.01 })
            .empty());

    model.multiPassGo();
    REQUIRE(model.multiPass().inProgress());
    REQUIRE(model.getWarning().empty());
    model.checkStatus();
    // (X feeding in for the first pass)
    REQUIRE(model.isMotorRunning(2));
    // Stopping the motors (e.g. Space) stops it
    model.stopAllMotors();
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Idle);
    model.checkStatus();
    REQUIRE(!model.isMotorRunning(1));
    REQUIRE(!model.isMotorRunning(2));

    // As does leaving the mode part way. (Back to the start first, so Enter
    // starts the passes rather than moving there: X stopped part way in)
    model.goToPosition(1, 0.0);
    model.goToPosition(2, 0.0);
    REQUIRE(runUntilStopped(model));
    model.multiPassGo();
    REQUIRE(model.multiPass().inProgress());
    model.changeMode(mgo::Mode::None);
    REQUIRE(!model.multiPass().inProgress());
    REQUIRE(!model.isMotorRunning(1));
}

namespace {

// Here: Z 10, X 5 (into the work is -X). Mem 1: Z 2, X 4.5. Mem 2: Z 10, X 5.
// Mem 3: Z only, at 4 (e.g. a shoulder)
mgo::MultiPassPositions testPositions()
{
    mgo::MultiPassPositions p;
    p.cutHere = 10.0;
    p.feedHere = 5.0;
    p.cutMemory = { 2.0, 10.0, 4.0, std::nullopt, std::nullopt, std::nullopt };
    p.feedMemory = { 4.5, 5.0, std::nullopt, std::nullopt, std::nullopt, std::nullopt };
    p.feedIntoWork = -1.0;
    return p;
}

// Runs the model's updates until it's no longer moving to a multi-pass's start
bool runUntilAtStart(mgo::Model& model, std::function<void()> eachUpdate = {})
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (model.multiPassMovingToStart()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        model.checkStatus();
        if (eachUpdate) {
            eachUpdate();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    model.checkStatus();
    return true;
}

} // end anonymous namespace

TEST_CASE("MultiPass: positions from here, by distances")
{
    mgo::MultiPassSetup setup;
    setup.cutDistance = -7.0;
    setup.feedInfeed = 0.5;
    auto r = mgo::resolveMultiPass(setup, testPositions());
    REQUIRE(r.error.empty());
    REQUIRE(r.range.cutStart == Approx(10.0));
    REQUIRE(r.range.cutEnd == Approx(3.0));
    REQUIRE(r.range.feedStart == Approx(5.0));
    REQUIRE(r.range.feedEnd == Approx(4.5));

    // Boring: X goes into the work the other way
    auto positions = testPositions();
    positions.feedIntoWork = 1.0;
    r = mgo::resolveMultiPass(setup, positions);
    REQUIRE(r.range.feedEnd == Approx(5.5));
}

TEST_CASE("MultiPass: positions from memory slots, either way round")
{
    // Mem 1 to Mem 2
    mgo::MultiPassSetup setup { .startMemory = 0, .cutEndMemory = 1, .feedEndMemory = 1 };
    auto r = mgo::resolveMultiPass(setup, testPositions());
    REQUIRE(r.error.empty());
    REQUIRE(r.range.cutStart == Approx(2.0));
    REQUIRE(r.range.cutEnd == Approx(10.0));
    REQUIRE(r.range.feedStart == Approx(4.5));
    REQUIRE(r.range.feedEnd == Approx(5.0));
    // Mem 2 to Mem 1
    setup = { .startMemory = 1, .cutEndMemory = 0, .feedEndMemory = 0 };
    r = mgo::resolveMultiPass(setup, testPositions());
    REQUIRE(r.error.empty());
    REQUIRE(r.range.cutStart == Approx(10.0));
    REQUIRE(r.range.cutEnd == Approx(2.0));
    REQUIRE(r.range.feedStart == Approx(5.0));
    REQUIRE(r.range.feedEnd == Approx(4.5));
}

TEST_CASE("MultiPass: Z to a shoulder in a memory slot, X by an infeed")
{
    mgo::MultiPassSetup setup { .cutEndMemory = 2, .feedInfeed = 0.25 };
    const auto r = mgo::resolveMultiPass(setup, testPositions());
    REQUIRE(r.error.empty());
    REQUIRE(r.range.cutStart == Approx(10.0));
    REQUIRE(r.range.cutEnd == Approx(4.0));
    REQUIRE(r.range.feedEnd == Approx(4.75));
}

TEST_CASE("MultiPass: positions which can't be used")
{
    const auto error = [](const mgo::MultiPassSetup& setup) {
        return mgo::resolveMultiPass(setup, testPositions()).error;
    };
    // Mem 3 has no X, so can't be a start
    REQUIRE(error({ .startMemory = 2, .cutDistance = 1.0 }) == "Mem 3 isn't set on both Z and X");
    REQUIRE(error({ .cutEndMemory = 3 }) == "Mem 4 has no Z position");
    REQUIRE(error({ .feedEndMemory = 2, .cutDistance = 1.0 }) == "Mem 3 has no X position");
    // Here is Mem 2's Z
    REQUIRE(error({ .cutEndMemory = 1 }) == "The Z start and end are the same");
    REQUIRE(error({}) == "The Z start and end are the same");
    REQUIRE(!error({ .cutDistance = 1.0, .feedInfeed = -0.1 }).empty());
    REQUIRE(!error({ .cutDistance = 1.0, .feedPerPass = -0.1 }).empty());
    REQUIRE(error({ .cutDistance = 1.0 }).empty()); // (an infeed of zero is fine)
}

TEST_CASE("MultiPass: the dialog's defaults")
{
    auto positions = testPositions();
    mgo::MultiPassSetup previous { .cutDistance = -7.0,
                                   .feedInfeed = 0.5,
                                   .feedPerPass = 0.1,
                                   .pause = true,
                                   .retractBeforeMoveToStart = false };

    // At Mem 2 (Z 10, X 5): start there, ending at the other slots set
    auto s = mgo::defaultMultiPassSetup(previous, positions);
    REQUIRE(s.startMemory == 1u);
    REQUIRE(s.cutEndMemory == 0u);
    REQUIRE(s.feedEndMemory == 0u);
    REQUIRE(s.cutDistance == Approx(-7.0));
    REQUIRE(s.feedInfeed == Approx(0.5));
    REQUIRE(s.feedPerPass == Approx(0.1));
    REQUIRE(s.pause);
    REQUIRE(s.retractBeforeMoveToStart); // (always)

    // Not at a memory slot: from here, by the distances used last time
    positions.cutHere = 11.0;
    s = mgo::defaultMultiPassSetup(previous, positions);
    REQUIRE(!s.startMemory);
    REQUIRE(!s.cutEndMemory);
    REQUIRE(!s.feedEndMemory);

    // ...but a memory slot used for an end last time is kept (e.g. a shoulder)
    previous.cutEndMemory = 2;
    s = mgo::defaultMultiPassSetup(previous, positions);
    REQUIRE(!s.startMemory);
    REQUIRE(s.cutEndMemory == 2u);
    REQUIRE(!s.feedEndMemory);

    // ...unless it's now the start (the cut can't end there)
    positions.cutHere = 2.0;
    positions.feedHere = 4.5; // (Mem 1)
    previous.cutEndMemory = 0;
    s = mgo::defaultMultiPassSetup(previous, positions);
    REQUIRE(s.startMemory == 0u);
    REQUIRE(s.cutEndMemory == 1u);
}

TEST_CASE("MultiPass: the number of passes")
{
    mgo::MultiPassRange range { .cutStart = 0.0, .cutEnd = 5.0, .feedStart = 5.0, .feedEnd = 4.5 };
    // Each pass a step in from the last, the first a step in from the start:
    // five steps of 0.1
    REQUIRE(mgo::multiPassCount(range, 0.1) == 5);
    REQUIRE(mgo::multiPassCount(range, 0.3) == 2); // (the last step smaller)
    REQUIRE(mgo::multiPassCount(range, 0.5) == 1); // (all in one)
    REQUIRE(mgo::multiPassCount(range, 0.0) == 0); // (repeats until stopped)
    range.feedEnd = 5.0;
    REQUIRE(mgo::multiPassCount(range, 0.1) == 1); // (one, at the start)
}

TEST_CASE("Model:   X's infeed is the opposite way to its retract")
{
    for (const auto direction : { mgo::XDirection::Outwards, mgo::XDirection::Inwards }) {
        mgo::MockConfigReader config;
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        model.setRetractionDirection(direction);
        const double intoWork = model.multiPassPositions().feedIntoWork;
        const double before = model.motorPosition(2);
        model.axis2Retract();
        REQUIRE(runUntilStopped(model));
        const double retracted = model.motorPosition(2) - before;
        REQUIRE(retracted != Approx(0.0));
        REQUIRE(retracted * intoWork < 0.0);
    }
}

TEST_CASE("Model:   Enter moves to a multi-pass's start, retracting first; Enter again cuts")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 200.0);
    model.setMotorSpeed(2, 50.0);
    // From here (Z 0, X 0): Z by 0.2, X in by 0.02
    model.changeMode(mgo::Mode::MultiPass);
    REQUIRE(model.setMultiPassSetup({ .cutDistance = 0.2, .feedInfeed = 0.02, .feedPerPass = 0.01 })
                .empty());
    const mgo::MultiPassRange range = model.getMultiPassRange();
    REQUIRE(model.multiPassAtStart());

    // Moved away (as after a multi-pass, or setting up)
    model.goToPosition(1, 0.5);
    model.goToPosition(2, 0.1);
    REQUIRE(runUntilStopped(model));
    REQUIRE(!model.multiPassAtStart());

    // The first Enter moves to the start: X retracts first, so is further
    // out than both where it was and the start while Z moves (by at least
    // MultiPassRetractClearance, 0.25 mm)
    const double intoWork = model.multiPassPositions().feedIntoWork;
    // (The moves above may have reset the speeds, as usual after a fast move)
    const double zSpeed = model.motorSpeed(1);
    const double xSpeed = model.motorSpeed(2);
    model.multiPassGo();
    REQUIRE(model.multiPassMovingToStart());
    REQUIRE(!model.multiPass().inProgress());
    bool zMovedWithXOut = true;
    REQUIRE(runUntilAtStart(model, [&] {
        if (model.isMotorRunning(1)) {
            const double x = model.motorPosition(2);
            zMovedWithXOut = zMovedWithXOut && (x - 0.1) * intoWork < -0.24
                && (x - range.feedStart) * intoWork < -0.24;
        }
    }));
    REQUIRE(zMovedWithXOut);
    REQUIRE(model.multiPassAtStart());
    REQUIRE(model.motorPosition(1) == Approx(range.cutStart).margin(0.0001));
    REQUIRE(model.motorPosition(2) == Approx(range.feedStart).margin(0.0001));
    REQUIRE(!model.getIsAxis2Retracted());
    REQUIRE(!model.multiPass().inProgress()); // (waiting for the next Enter)
    // (The speeds are as they were, not the full speed Z moved at)
    REQUIRE(model.motorSpeed(1) == Approx(zSpeed));
    REQUIRE(model.motorSpeed(2) == Approx(xSpeed));

    // The second starts cutting
    model.multiPassGo();
    REQUIRE(model.multiPass().inProgress());
    REQUIRE(model.multiPass().totalPasses() == 2);
    model.stopAllMotors();
}

TEST_CASE("Model:   without a retract, X moves away from the work before Z, and in after")
{
    for (const bool startFurtherOut : { true, false }) {
        mgo::MockConfigReader config;
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        model.setMotorSpeed(1, 200.0);
        const double intoWork = model.multiPassPositions().feedIntoWork;
        // The start is here: Z 0, X 0
        model.changeMode(mgo::Mode::MultiPass);
        REQUIRE(model
                    .setMultiPassSetup(
                        { .cutDistance = 0.2,
                          .feedInfeed = 0.02,
                          .feedPerPass = 0.01,
                          .retractBeforeMoveToStart = false })
                    .empty());
        // Away along Z, and in or out from the start along X
        model.goToPosition(1, 0.3);
        model.goToPosition(2, (startFurtherOut ? 0.05 : -0.05) * intoWork);
        REQUIRE(runUntilStopped(model));

        model.multiPassGo();
        bool bothMoved = false;
        bool xAtStartWhenZMoved = true;
        bool zAtStartWhenXMoved = true;
        REQUIRE(runUntilAtStart(model, [&] {
            const bool z = model.isMotorRunning(1);
            const bool x = model.isMotorRunning(2);
            bothMoved = bothMoved || (z && x);
            if (z) {
                xAtStartWhenZMoved
                    = xAtStartWhenZMoved && std::abs(model.motorPosition(2)) < 0.0001;
            }
            if (x) {
                zAtStartWhenXMoved
                    = zAtStartWhenXMoved && std::abs(model.motorPosition(1)) < 0.0001;
            }
        }));
        REQUIRE(!bothMoved); // (one at a time)
        INFO("Start further out: " << startFurtherOut);
        if (startFurtherOut) {
            // X out to the start first, then Z along
            REQUIRE(xAtStartWhenZMoved);
        } else {
            // Z along first, then X in to the start
            REQUIRE(zAtStartWhenXMoved);
        }
        REQUIRE(model.multiPassAtStart());
        REQUIRE(!model.getIsAxis2Retracted());
    }
}

TEST_CASE("Model:   Space stops a move to a multi-pass's start")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 20.0);
    model.changeMode(mgo::Mode::MultiPass);
    REQUIRE(model.setMultiPassSetup({ .cutDistance = 0.2, .feedPerPass = 0.01 }).empty());
    model.goToPosition(1, 2.0);
    REQUIRE(runUntilStopped(model));
    model.multiPassGo();
    model.checkStatus();
    REQUIRE(model.multiPassMovingToStart());
    model.stopAllMotors();
    REQUIRE(!model.multiPassMovingToStart());
    model.checkStatus();
    REQUIRE(!model.isMotorRunning(1));
    REQUIRE(!model.isMotorRunning(2));
    REQUIRE(!model.multiPass().inProgress());
}

namespace {

// A model whose mock spindle turns, with 700 encoder pulses per revolution
// (as on the lathe), set up for threading at 1mm pitch: 1000 Z steps per rev
struct ThreadingTestModel {
    // (spindleNormal false: the spindle turns the other way, so its pulse
    // count goes down)
    explicit ThreadingTestModel(
        long pulseDelayMicroseconds,
        std::map<std::string, std::string> extraConfig = {},
        bool spindleNormal = true)
        : config([&] {
            extraConfig["RotaryEncoderGearingDivisor"] = "100"; // (35:100)
            return extraConfig;
        }())
        , gpio(
              false,
              [&] {
                  mgo::MockGpioOptions options;
                  options.rotaryDirectionNormal = spindleNormal;
                  options.rotaryEncoderDelayMicroseconds = pulseDelayMicroseconds;
                  return options;
              }())
        , model(gpio, config)
        , spindleSign(spindleNormal ? 1 : -1)
    {
        model.initialise();
        std::istringstream threads("[Test | ISO]\nM6, 6, 1\n");
        std::vector<std::string> errors;
        model.setThreads(mgo::readThreads(threads, errors));
        model.setThread({ 0, 0, false });
        REQUIRE(model.getThread()->pitchMm == Approx(1.0));
        model.changeMode(mgo::Mode::Threading);
        // (The spindle's speed is known once it's done a revolution)
        REQUIRE(waitFor(
            [this] { return model.getRotaryEncoderRpm() > 30.f; }, std::chrono::seconds(5)));
        // (As the controller's ticks would: a pass needs to know which way the
        // spindle has been turning)
        runFor(std::chrono::milliseconds(150));
    }
    // How far a pulse is from a whole revolution of the encoder's count
    static int64_t pulsesFromWholeRev(int64_t pulses)
    {
        const int64_t r = ((pulses % PULSES_PER_REV) + PULSES_PER_REV) % PULSES_PER_REV;
        return std::min(r, PULSES_PER_REV - r);
    }
    // Starts a pass to the given step, running the model's updates until the
    // backlash has been taken up and the pass itself has started
    void startPass(long endStep)
    {
        model.axis1GoToStep(endStep);
        waitForPassToStart();
    }
    // Runs the model's updates until a move's backlash has been taken up and
    // the pass itself has started
    void waitForPassToStart()
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (model.isMotionSequenceRunning()) {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            model.checkStatus();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        REQUIRE(model.isMotorRunning(1));
    }
    // Waits for Z to get going, returning the pulse count when it started.
    // Each reading is worked out from the spindle's position and how far Z
    // has gone, and can only come out late: on a busy machine, the test's
    // thread can wake a few ms after Z has moved (several pulses), and Z can
    // be a few steps behind the spindle (its thread isn't real-time here). A
    // pass can't start early, so the earliest of the readings over a while
    // is the best. (The position, not the count, as that's what Z follows.
    // When the mock encoder's thread runs late, the count falls behind, and
    // the position runs on past it by up to 2 ms, i.e. 5 pulses here: against
    // the count, Z looked that far early)
    int64_t pulsesWhenZStarts()
    {
        const long start = model.motorStep(1);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        std::optional<int64_t> earliest;
        std::optional<std::chrono::steady_clock::time_point> end;
        while (!end || std::chrono::steady_clock::now() < *end) {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            // (Read the position either side of Z's step, so a delay between
            // them shows, and the reading is dropped)
            const double position = model.getSpindlePosition();
            const long z = model.motorStep(1);
            if (z != start && std::abs(model.getSpindlePosition() - position) <= 1.0) {
                if (!end) {
                    end = std::chrono::steady_clock::now() + std::chrono::milliseconds(40);
                }
                const int64_t started = std::llround(
                    position
                    - spindleSign * static_cast<double>(std::abs(z - start)) / STEPS_PER_PULSE);
                if (!earliest || spindleSign * (started - *earliest) < 0) {
                    earliest = started;
                }
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        return *earliest;
    }
    // Runs the model's updates for a while (as the controller's ticks would)
    void runFor(std::chrono::milliseconds time)
    {
        const auto end = std::chrono::steady_clock::now() + time;
        while (std::chrono::steady_clock::now() < end) {
            model.checkStatus();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    static constexpr int64_t PULSES_PER_REV = 700;
    static constexpr double STEPS_PER_PULSE = 1'000.0 / 700.0;
    TestConfigReader config;
    mgo::MockGpio gpio;
    mgo::Model model;
    // (Which way the encoder's count goes)
    const int spindleSign;
};

} // end anonymous namespace

TEST_CASE("Threading: Z follows the spindle's position, even as its speed changes", "[timing]")
{
    ThreadingTestModel t(400);
    t.startPass(5'000); // (5mm, i.e. five revolutions)
    // The pass starts at a whole revolution of the encoder's count
    const int64_t started = t.pulsesWhenZStarts();
    REQUIRE(ThreadingTestModel::pulsesFromWholeRev(started) <= 5);
    const int64_t startPulse = (started + 350) / 700 * 700;

    // Z is where the spindle's position says, i.e. the pitch per revolution
    // since the start. (Read one after the other, so allow a few steps)
    const auto checkPosition = [&] {
        const double position = t.model.getSpindlePosition();
        const long expected = std::lround(
            (position - static_cast<double>(startPulse)) * ThreadingTestModel::STEPS_PER_PULSE);
        const long z = t.model.motorStep(1);
        INFO("spindle " << position << ", Z step " << z << ", expected " << expected);
        REQUIRE(std::abs(z - expected) <= 6);
    };
    t.runFor(std::chrono::milliseconds(300));
    checkPosition();
    t.runFor(std::chrono::milliseconds(300));
    checkPosition();
    // The spindle slows (e.g. under the cutting load), to half speed: Z keeps
    // to the pitch, rather than running on at the old speed
    t.gpio.setRotaryEncoderDelayMicroseconds(800);
    t.runFor(std::chrono::milliseconds(300));
    checkPosition();
    t.runFor(std::chrono::milliseconds(300));
    checkPosition();

    // It ends exactly at the end
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (t.model.isMotorRunning(1)) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        t.runFor(std::chrono::milliseconds(50));
    }
    REQUIRE(t.model.motorStep(1) == 5'000);
    REQUIRE(t.model.getWarning().empty());
}

TEST_CASE("Threading: every pass starts at the same spindle angle", "[timing]")
{
    ThreadingTestModel t(300);
    // Out, back and out again: each starts at a whole revolution
    for (const long end : { 1'000L, 0L, 1'000L }) {
        t.startPass(end);
        const int64_t started = t.pulsesWhenZStarts();
        INFO("Pass to " << end << " started at pulse " << started);
        REQUIRE(ThreadingTestModel::pulsesFromWholeRev(started) <= 5);
        REQUIRE(waitFor([&t] { return !t.model.isMotorRunning(1); }, std::chrono::seconds(5)));
        REQUIRE(t.model.motorStep(1) == end);
        t.model.checkStatus();
    }
}

TEST_CASE("Threading: a pass follows a spindle turning the other way", "[timing]")
{
    // (Its pulse count goes down: the pass must wait for the count to come
    // down to its start, not up)
    ThreadingTestModel t(300, {}, false);
    REQUIRE(t.model.getSpindlePulses() < 0);
    for (const long end : { 1'000L, 0L }) {
        t.startPass(end);
        const int64_t started = t.pulsesWhenZStarts();
        INFO("Pass to " << end << " started at pulse " << started);
        REQUIRE(ThreadingTestModel::pulsesFromWholeRev(started) <= 5);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (t.model.isMotorRunning(1)) {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            t.runFor(std::chrono::milliseconds(20));
        }
        REQUIRE(t.model.motorStep(1) == end);
        REQUIRE(t.model.getWarning().empty());
    }
}

TEST_CASE("Threading: a pass waits until it's known which way the spindle is turning", "[timing]")
{
    // Which way comes from how far the spindle's count has moved over the
    // last tenth of a second or so (not from the encoder's latest edge, which
    // a stray edge can flip): without that, a pass won't start
    TestConfigReader config({ { "RotaryEncoderGearingDivisor", "100" } });
    mgo::MockGpio gpio(false, [] {
        mgo::MockGpioOptions options;
        options.rotaryDirectionNormal = true;
        options.rotaryEncoderDelayMicroseconds = 300;
        return options;
    }());
    mgo::Model model(gpio, config);
    model.initialise();
    std::istringstream threads("[Test | ISO]\nM6, 6, 1\n");
    std::vector<std::string> errors;
    model.setThreads(mgo::readThreads(threads, errors));
    model.setThread({ 0, 0, false });
    model.changeMode(mgo::Mode::Threading);
    REQUIRE(
        waitFor([&model] { return model.getRotaryEncoderRpm() > 30.f; }, std::chrono::seconds(5)));
    // (The model's first look at the spindle)
    model.checkStatus();
    const long start = model.motorStep(1);
    model.axis1GoToStep(1'000);
    // (Z's backlash is taken up first, by a step. Well within the tenth of a
    // second, so the pass can't yet start)
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    while (model.isMotionSequenceRunning() && std::chrono::steady_clock::now() < deadline) {
        model.checkStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(!model.isMotionSequenceRunning());
    REQUIRE(waitFor([&model] { return !model.isMotorRunning(1); }, std::chrono::seconds(1)));
    REQUIRE(std::abs(model.motorStep(1) - start) <= 1);
    INFO(model.getWarning());
    REQUIRE(model.getWarning().find("which way") != std::string::npos);
}

TEST_CASE("Threading: Z's backlash is taken up before a pass reverses", "[timing]")
{
    // More backlash than half the pitch (500 steps): taken up while following
    // the spindle, Z would fall far enough behind for the pass to be stopped
    ThreadingTestModel t(300, { { "Axis1BacklashCompensationSteps", "600" } });
    REQUIRE(waitFor([&t] { return !t.model.isMotorRunning(1); }, std::chrono::seconds(5)));
    const long home = t.model.motorStep(1);
    for (const long end : { home + 1'000, home, home + 1'000 }) {
        t.startPass(end);
        const int64_t started = t.pulsesWhenZStarts();
        INFO("Pass to " << end << " started at pulse " << started);
        REQUIRE(ThreadingTestModel::pulsesFromWholeRev(started) <= 5);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (t.model.isMotorRunning(1)) {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            t.runFor(std::chrono::milliseconds(20));
        }
        REQUIRE(t.model.motorStep(1) == end);
        INFO("Warning: " << t.model.getWarning());
        REQUIRE(t.model.getWarning().empty());
    }
}

TEST_CASE("Threading: a pass stops if Z can't keep up with the spindle", "[timing]")
{
    ThreadingTestModel t(1'000);
    t.startPass(20'000);
    t.pulsesWhenZStarts();
    t.runFor(std::chrono::milliseconds(100));
    REQUIRE(t.model.isMotorRunning(1));
    // Z may follow at up to twice the speed it needed at the start, so a
    // spindle going (much) faster than that leaves it behind
    t.gpio.setRotaryEncoderDelayMicroseconds(100);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (t.model.isMotorRunning(1)) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        t.runFor(std::chrono::milliseconds(20));
    }
    REQUIRE(t.model.motorStep(1) < 20'000);
    REQUIRE(t.model.getWarning().find("keep up") != std::string::npos);
}

TEST_CASE("Threads: reading the table")
{
    std::istringstream in(R"(# A comment
[Metric | ISO]
M6, 6, 1
M10 x 1.25, 10mm, 1.25 mm
bad line
, 3, 0.5
M4, four, 0.7
M4, 4, 0

  # (indented comment)
[Whitworth | whitworth]
3/8" BSW, 3/8", 16 tpi
No. 10 thing, 0.19in, 32TPI
[Empty | BA]
[Bad form | Acme]
M3, 3, 0.5
[No bar]
M3, 3, 0.5
)");
    std::vector<std::string> errors;
    const mgo::ThreadTable table = mgo::readThreads(in, errors);
    // (The empty category is left out, and the threads in the bad ones)
    REQUIRE(table.size() == 2);
    REQUIRE(table.at(0).name == "Metric");
    REQUIRE(table.at(0).threads.size() == 2);
    REQUIRE(table.at(0).threads.at(1).name == "M10 x 1.25");
    REQUIRE(table.at(0).threads.at(1).majorDiameterMm == Approx(10.0));
    REQUIRE(table.at(0).threads.at(1).pitchMm == Approx(1.25));
    REQUIRE(!table.at(0).threads.at(1).tpi);

    const auto& whit = table.at(1);
    REQUIRE(whit.form == mgo::ThreadForm::Whitworth);
    REQUIRE(whit.threads.size() == 2);
    const auto& bsw = whit.threads.at(0);
    REQUIRE(bsw.name == "3/8\" BSW");
    REQUIRE(bsw.inchDiameter);
    REQUIRE(bsw.majorDiameterMm == Approx(9.525));
    REQUIRE(bsw.tpi == Approx(16.0));
    REQUIRE(bsw.pitchMm == Approx(1.5875));
    REQUIRE(whit.threads.at(1).majorDiameterMm == Approx(0.19 * 25.4));
    REQUIRE(whit.threads.at(1).pitchMm == Approx(25.4 / 32.0));

    // Each bad line is reported, by number
    REQUIRE(errors.size() == 6);
    REQUIRE(errors.at(0).starts_with("line 5:")); // (bad line)
    REQUIRE(errors.at(3).starts_with("line 8:")); // (zero pitch)
    REQUIRE(errors.at(4).starts_with("line 15:")); // (Acme)
    REQUIRE(errors.at(5).starts_with("line 17:")); // (no bar)

    // A thread before any category
    std::istringstream early("M6, 6, 1\n");
    errors.clear();
    REQUIRE(mgo::readThreads(early, errors).empty());
    REQUIRE(errors.size() == 1);
}

TEST_CASE("Threads: figures from the forms")
{
    std::istringstream in(
        "[M | ISO]\nM6, 6, 1\n[W | Whitworth]\n3/8\" BSW, 3/8\", 16 tpi\n"
        "[B | BA]\n0BA, 6, 1\n");
    std::vector<std::string> errors;
    const auto table = mgo::readThreads(in, errors);
    REQUIRE(errors.empty());
    const auto& m6 = table.at(0).threads.at(0);
    REQUIRE(m6.maleOd() == Approx(6.0));
    REQUIRE(m6.maleDepth() == Approx(0.613).margin(0.0005));
    REQUIRE(m6.femaleBore() == Approx(4.917).margin(0.0005));
    REQUIRE(m6.femaleDepth() == Approx(0.541).margin(0.0005));
    const auto& bsw = table.at(1).threads.at(0);
    REQUIRE(bsw.maleDepth() == Approx(1.016).margin(0.001));
    REQUIRE(bsw.femaleBore() == Approx(7.492).margin(0.001));
    REQUIRE(bsw.femaleDepth() == Approx(bsw.maleDepth()));
    const auto& ba = table.at(2).threads.at(0);
    REQUIRE(ba.maleDepth() == Approx(0.6));
    REQUIRE(ba.femaleBore() == Approx(4.8));
    REQUIRE(mgo::threadFormInfo(mgo::ThreadForm::Ba).angle == Approx(47.5));

    REQUIRE(mgo::describePitch(m6) == "1 mm");
    REQUIRE(mgo::describePitch(bsw) == "16 tpi (1.5875 mm)");
}

TEST_CASE("Threads: the supplied threadpitches.cfg")
{
    std::vector<std::string> errors;
    const auto table = mgo::readThreadsFile(LC_SOURCE_DIR "/threadpitches.cfg", errors);
    INFO((errors.empty() ? "" : errors.front()));
    REQUIRE(errors.empty());
    REQUIRE(table.size() >= 8);
    for (const auto& category : table) {
        for (const auto& thread : category.threads) {
            INFO(thread.name);
            REQUIRE(thread.pitchMm > 0.0);
            REQUIRE(thread.pitchMm < 4.0);
            REQUIRE(thread.majorDiameterMm > thread.femaleBore());
            REQUIRE(thread.femaleBore() > 0.0);
        }
    }
    // e.g. M12, as the old built-in table had it
    const auto& coarse = table.at(0);
    REQUIRE(coarse.name == "Metric coarse");
    const auto m12 = std::ranges::find(coarse.threads, std::string("M12"), &mgo::Thread::name);
    REQUIRE(m12 != coarse.threads.end());
    REQUIRE(m12->pitchMm == Approx(1.75));
    REQUIRE(m12->femaleBore() == Approx(10.106).margin(0.001));
}

TEST_CASE("Model:   choosing a thread")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    std::istringstream in("[M | ISO]\nM6, 6, 1\nM8, 8, 1.25\n");
    std::vector<std::string> errors;
    model.setThreads(mgo::readThreads(in, errors));
    REQUIRE(model.getThread()->name == "M6");
    // A female thread retracts X inwards (boring), a male one outwards
    model.setThread({ 0, 1, true });
    REQUIRE(model.getThread()->name == "M8");
    REQUIRE(model.getThreadChoice().female);
    REQUIRE(model.getRetractionDirection() == mgo::XDirection::Inwards);
    model.setThread({ 0, 0, false });
    REQUIRE(model.getRetractionDirection() == mgo::XDirection::Outwards);
    // (Out of range is ignored)
    model.setThread({ 3, 0, true });
    REQUIRE(model.getThread()->name == "M6");
    // No threads: none chosen
    model.setThreads({});
    REQUIRE(model.getThread() == nullptr);
}

TEST_CASE("Model:   threading passes are set up only in threading mode")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    std::istringstream in("[M | ISO]\nM6, 6, 1\nM8, 8, 1.25\n");
    std::vector<std::string> errors;
    model.setThreads(mgo::readThreads(in, errors));
    model.setThread({ 0, 0, false });
    const mgo::MultiPassSetup setup { .cutDistance = 1.0, .feedInfeed = 0.6, .feedPerPass = 0.1 };
    REQUIRE(!model.setThreadingPassesSetup(setup).empty());
    REQUIRE(!model.threadingPassesSet());

    model.changeMode(mgo::Mode::Threading);
    // The dialog starts at the thread's depth (M6: 0.613 x 1 mm)
    REQUIRE(
        model.threadingPassesDialogSetup().feedInfeed == Approx(model.getThread()->maleDepth()));
    REQUIRE(model.getThread()->maleDepth() == Approx(0.613).epsilon(0.001));
    REQUIRE(model.threadingPassesDialogSetup().retract);
    REQUIRE(model.setThreadingPassesSetup(setup).empty());
    REQUIRE(model.threadingPassesSet());
    // (Always retracting)
    REQUIRE(model.getThreadingPassesSetup().retract);
    REQUIRE(model.activeMultiPassSetup().feedInfeed == Approx(0.6));
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::a, model));
    // The same thread again: as last time
    REQUIRE(model.threadingPassesDialogSetup().feedInfeed == Approx(0.6));

    // Choosing a thread again (which changes mode) clears them; a different
    // thread starts at its own depth (M8: 0.613 x 1.25 mm)
    model.setThread({ 0, 1, false });
    model.changeMode(mgo::Mode::Threading);
    REQUIRE(!model.threadingPassesSet());
    REQUIRE(
        model.threadingPassesDialogSetup().feedInfeed == Approx(model.getThread()->maleDepth()));
    REQUIRE(model.getThread()->pitchMm == Approx(1.25));
    model.multiPassGo(); // (does nothing: not set up)
    REQUIRE(!model.multiPass().inProgress());
    REQUIRE(!model.multiPassMovingToStart());
}

TEST_CASE("Model:   threading passes, each locked to the spindle", "[timing]")
{
    ThreadingTestModel t(300);
    REQUIRE(waitFor([&t] { return !t.model.isMotorRunning(1); }, std::chrono::seconds(5)));
    t.model.checkStatus();
    t.model.setMotorSpeed(2, 100.0);
    // Z 1 mm (a revolution, at M6's pitch), X in 0.02 by 0.01: two passes
    REQUIRE(
        t.model
            .setThreadingPassesSetup(
                { .cutDistance = 1.0, .feedInfeed = 0.02, .feedPerPass = 0.01, .retract = false })
            .empty());
    const double zStart = t.model.getMultiPassRange().cutStart;
    const double xEnd = t.model.getMultiPassRange().feedEnd;
    t.model.multiPassGo();
    REQUIRE(t.model.getWarning().empty());
    REQUIRE(t.model.multiPass().inProgress());
    REQUIRE(t.model.multiPass().plan().cut == mgo::MultiPassCut::Thread);
    // (Retracting, though the setup said not to)
    REQUIRE(t.model.multiPass().plan().retract);
    REQUIRE(t.model.multiPass().totalPasses() == 2);
    // Only Space, speeds and units while it runs
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::a, t.model));

    // Each pass starts at a whole revolution of the spindle. While Z follows
    // the spindle, its steps from the start give the pulses since the pass
    // started, so any reading during the cut shows where it started (to
    // within a few steps, as Z and the spindle are read one after the other).
    // A reading can only come out late (Z or the test's thread held up on a
    // busy machine), so the earliest during the cut is kept. A pass that
    // wasn't synchronised could start up to half a revolution (350 pulses)
    // away
    const long startStep = t.model.motorStep(1);
    std::map<int, int64_t> passStarts; // (by pass)
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (t.model.multiPass().inProgress()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        t.model.checkStatus();
        const int pass = t.model.multiPass().pass();
        // (The position, which Z follows: see pulsesWhenZStarts())
        const double position = t.model.getSpindlePosition();
        const long steps = std::abs(t.model.motorStep(1) - startStep);
        if (t.model.multiPass().state() == mgo::MultiPass::State::Cutting && steps > 50
            && steps < 950) {
            const int64_t started = std::llround(
                position - static_cast<double>(steps) / ThreadingTestModel::STEPS_PER_PULSE);
            if (!passStarts.contains(pass) || started < passStarts[pass]) {
                passStarts[pass] = started;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    INFO(t.model.multiPass().message());
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(passStarts.size() == 2);
    for (const auto& [pass, pulses] : passStarts) {
        INFO("Pass " << pass << " started at pulse " << pulses);
        REQUIRE(ThreadingTestModel::pulsesFromWholeRev(pulses) <= 10);
    }
    REQUIRE(t.model.motorPosition(1) == Approx(zStart).margin(0.0001));
    REQUIRE(t.model.motorPosition(2) == Approx(xEnd).margin(0.0001));
    REQUIRE(!t.model.getIsAxis2Retracted());
    REQUIRE(t.model.getWarning().empty());
    // Still in threading mode, ready to go again
    REQUIRE(t.model.getMode() == mgo::Mode::Threading);
    REQUIRE(t.model.threadingPassesSet());
}

namespace {

// Runs a threading model's updates until its multi-pass is paused, finished
// or stopped
void runThreadingPasses(ThreadingTestModel& t)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (t.model.multiPass().inProgress()
           && t.model.multiPass().state() != mgo::MultiPass::State::Paused) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        t.model.checkStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// Runs a threading model's updates until a move (e.g. to the start, or a
// nudge) is over
void runUntilMoved(ThreadingTestModel& t)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (t.model.multiPassMovingToStart() || t.model.isMotionSequenceRunning()
           || t.model.isMotorRunning(1) || t.model.isMotorRunning(2)) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        t.model.checkStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

} // end anonymous namespace

TEST_CASE("Model:   spring passes after the threading passes", "[timing]")
{
    ThreadingTestModel t(300);
    REQUIRE(waitFor([&t] { return !t.model.isMotorRunning(1); }, std::chrono::seconds(5)));
    t.model.checkStatus();
    t.model.setMotorSpeed(2, 100.0);
    // One pass, in 0.01
    REQUIRE(t.model
                .setThreadingPassesSetup(
                    { .cutDistance = 1.0, .feedInfeed = 0.01, .feedPerPass = 0.01 })
                .empty());
    const double zStart = t.model.getMultiPassRange().cutStart;
    const double xEnd = t.model.getMultiPassRange().feedEnd;
    REQUIRE(!t.model.springPassesAvailable());
    t.model.multiPassGo();
    runThreadingPasses(t);
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(t.model.springPassesAvailable());
    REQUIRE(t.model.springPassAtStart());
    REQUIRE(!t.model.springPasses());

    // Enter takes a spring pass at the same depth, then pauses
    t.model.multiPassGo();
    REQUIRE(t.model.multiPass().inProgress());
    REQUIRE(t.model.springPasses());
    REQUIRE(t.model.multiPass().plan().cut == mgo::MultiPassCut::Thread);
    runThreadingPasses(t);
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Paused);
    REQUIRE(t.model.multiPass().pass() == 1);
    REQUIRE(t.model.motorPosition(2) == Approx(xEnd).margin(0.0001));

    // A fine nudge in (W) is allowed while paused, and the next pass is there
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::W, t.model));
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::w, t.model));
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::AltW, t.model));
    const double intoWork = xEnd < t.model.getMultiPassRange().feedStart ? -1.0 : 1.0;
    t.model.nudge(
        2,
        mgo::axisDirection(intoWork < 0.0 ? mgo::XDirection::Inwards : mgo::XDirection::Outwards),
        0.01);
    runUntilMoved(t);
    const double nudged = t.model.motorPosition(2);
    REQUIRE(nudged == Approx(xEnd + intoWork * 0.01).margin(0.0001));
    t.model.multiPassGo();
    runThreadingPasses(t);
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Paused);
    REQUIRE(t.model.multiPass().pass() == 2);
    REQUIRE(t.model.motorPosition(2) == Approx(nudged).margin(0.0001));
    REQUIRE(t.model.motorPosition(1) == Approx(zStart).margin(0.0001));

    const mgo::XDirection in
        = intoWork < 0.0 ? mgo::XDirection::Inwards : mgo::XDirection::Outwards;
    const mgo::XDirection out
        = intoWork < 0.0 ? mgo::XDirection::Outwards : mgo::XDirection::Inwards;

    // X moved out while paused (e.g. to try the nut on): Enter takes it back
    // to the last depth, rather than cutting from there; Enter again cuts
    t.model.nudge(2, mgo::axisDirection(out), 0.05);
    runUntilMoved(t);
    REQUIRE(!t.model.springPassAtStart());
    t.model.multiPassGo();
    REQUIRE(!t.model.multiPass().inProgress());
    REQUIRE(t.model.multiPass().message().empty()); // (not "stopped")
    REQUIRE(t.model.multiPassMovingToStart());
    runUntilMoved(t);
    REQUIRE(t.model.motorPosition(2) == Approx(nudged).margin(0.0001));
    REQUIRE(t.model.springPassAtStart());
    t.model.multiPassGo();
    REQUIRE(t.model.multiPass().inProgress());
    runThreadingPasses(t);
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Paused);
    REQUIRE(t.model.motorPosition(2) == Approx(nudged).margin(0.0001));

    // Z moved along while paused (e.g. off the end): allowed between spring
    // passes. Enter while it's moving waits; once it's stopped, Enter takes it
    // back to the last pass's start, then Enter again cuts
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::RIGHT, t.model));
    REQUIRE(mgo::keyAllowedInCurrentMode(mgo::key::LEFT, t.model));
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::AltRight, t.model));
    // (In threading mode, the move is a pass: Z's backlash is taken up, by a
    // step, then it waits for the spindle. Polling for Z running could miss
    // the step and never see the pass, as it starts on a later update)
    t.model.goToPosition(1, zStart - 0.5);
    t.waitForPassToStart();
    t.model.multiPassGo();
    REQUIRE(t.model.getWarning() == "Stop the motors first");
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Paused);
    runUntilMoved(t);
    REQUIRE(t.model.motorPosition(1) == Approx(zStart - 0.5).margin(0.0001));
    REQUIRE(!t.model.springPassAtStart());
    t.model.multiPassGo();
    REQUIRE(!t.model.multiPass().inProgress());
    REQUIRE(t.model.multiPassMovingToStart());
    runUntilMoved(t);
    REQUIRE(t.model.motorPosition(1) == Approx(zStart).margin(0.0001));
    REQUIRE(t.model.motorPosition(2) == Approx(nudged).margin(0.0001));
    REQUIRE(t.model.springPassAtStart());
    t.model.multiPassGo();
    runThreadingPasses(t);
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Paused);
    REQUIRE(t.model.getWarning().empty());

    // Space ends them; Enter takes another
    t.model.stopAllMotors();
    REQUIRE(!t.model.multiPass().inProgress());
    REQUIRE(t.model.springPassAtStart());
    t.model.multiPassGo();
    REQUIRE(t.model.springPasses());
    REQUIRE(t.model.multiPass().pass() == 1);
    t.model.stopAllMotors();
    runUntilMoved(t);

    // Stopped, X moved out without retracting: Enter goes back to the last
    // depth first
    t.model.nudge(2, mgo::axisDirection(out), 0.05);
    runUntilMoved(t);
    REQUIRE(!t.model.springPassAtStart());
    t.model.multiPassGo();
    REQUIRE(t.model.multiPassMovingToStart());
    runUntilMoved(t);
    REQUIRE(t.model.motorPosition(2) == Approx(nudged).margin(0.0001));

    // Stopped, X nudged in: deeper is on purpose, so Enter cuts from there
    t.model.nudge(2, mgo::axisDirection(in), 0.01);
    runUntilMoved(t);
    const double deeper = t.model.motorPosition(2);
    REQUIRE(deeper == Approx(nudged + intoWork * 0.01).margin(0.0001));
    REQUIRE(t.model.springPassAtStart());
    t.model.multiPassGo();
    INFO("Warning: " << t.model.getWarning());
    REQUIRE(t.model.multiPass().inProgress());
    runThreadingPasses(t);
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Paused);
    REQUIRE(t.model.motorPosition(2) == Approx(deeper).margin(0.0001));
    t.model.stopAllMotors();
    runUntilMoved(t);

    // Away from the start (e.g. retracted, or stopped part way): Enter moves
    // back to the start of the cut, at the last depth, then takes a pass
    t.model.axis2Retract();
    runUntilMoved(t);
    REQUIRE(!t.model.springPassAtStart());
    t.model.multiPassGo();
    REQUIRE(t.model.multiPassMovingToStart());
    runUntilMoved(t);
    REQUIRE(t.model.springPassAtStart());
    REQUIRE(t.model.motorPosition(1) == Approx(zStart).margin(0.0001));
    REQUIRE(t.model.motorPosition(2) == Approx(deeper).margin(0.0001));
    t.model.multiPassGo();
    runThreadingPasses(t);
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Paused);
    REQUIRE(t.model.getWarning().empty());

    // Setting the passes up again (or changing mode) ends spring passes
    t.model.stopAllMotors();
    runUntilMoved(t);
    REQUIRE(t.model
                .setThreadingPassesSetup(
                    { .cutDistance = 1.0, .feedInfeed = 0.01, .feedPerPass = 0.01 })
                .empty());
    REQUIRE(!t.model.springPassesAvailable());
}

TEST_CASE("Model:   threading passes with a constant area and a compound infeed", "[timing]")
{
    ThreadingTestModel t(300);
    REQUIRE(waitFor([&t] { return !t.model.isMotorRunning(1); }, std::chrono::seconds(5)));
    t.model.checkStatus();
    t.model.setMotorSpeed(2, 100.0);
    // Both on the first time
    REQUIRE(t.model.threadingPassesDialogSetup().constantArea);
    REQUIRE(t.model.threadingPassesDialogSetup().compoundInfeed);
    REQUIRE(t.model.getCompoundInfeedAngleDeg() == Approx(29.5));
    // In 0.03, the first pass 0.02: then the minimum (0.02) takes it to the
    // end
    REQUIRE(t.model
                .setThreadingPassesSetup(
                    { .cutDistance = 1.0,
                      .feedInfeed = 0.03,
                      .feedPerPass = 0.02,
                      .constantArea = true,
                      .compoundInfeed = true })
                .empty());
    const double zStart = t.model.getMultiPassRange().cutStart;
    t.model.multiPassGo();
    REQUIRE(t.model.multiPass().inProgress());
    REQUIRE(t.model.multiPass().plan().constantArea);
    REQUIRE(t.model.multiPass().plan().feedMinimum == Approx(0.02));
    // (The cut goes the positive way, so Z moves along that way)
    const double perX = std::tan(29.5 * M_PI / 180.0);
    REQUIRE(t.model.multiPass().plan().cutShiftPerFeed == Approx(perX));
    REQUIRE(t.model.multiPass().totalPasses() == 2);

    // Where Z is as each pass starts cutting, and how far X has gone in
    std::vector<std::pair<double, double>> starts;
    bool wasCutting = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (t.model.multiPass().inProgress()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        t.model.checkStatus();
        const bool cutting = t.model.multiPass().state() == mgo::MultiPass::State::Cutting;
        if (cutting && !wasCutting) {
            starts.emplace_back(t.model.motorPosition(1), t.model.multiPass().fed());
        }
        wasCutting = cutting;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    INFO(t.model.multiPass().message());
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(starts.size() == 2);
    REQUIRE(starts[0].second == Approx(0.02));
    REQUIRE(starts[1].second == Approx(0.03));
    for (const auto& [z, fed] : starts) {
        INFO("X in " << fed << ", Z at " << z);
        // (To the nearest step: 1 um here)
        REQUIRE(z == Approx(zStart + fed * perX).margin(0.0006));
    }
    REQUIRE(t.model.getWarning().empty());

    // Spring passes start where the last pass did
    REQUIRE(t.model.springPassAtStart());
    t.model.multiPassGo();
    REQUIRE(t.model.springPasses());
    REQUIRE(t.model.multiPass().plan().cutStart == Approx(starts[1].first).margin(0.0006));
    REQUIRE(t.model.multiPass().plan().cutShiftPerFeed == 0.0);
    runThreadingPasses(t);
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Paused);
    t.model.stopAllMotors();
}

TEST_CASE("Model:   threading passes stop after a pass if the encoder loses pulses", "[timing]")
{
    ThreadingTestModel t(300);
    REQUIRE(waitFor([&t] { return !t.model.isMotorRunning(1); }, std::chrono::seconds(5)));
    t.model.checkStatus();
    t.model.setMotorSpeed(2, 100.0);
    REQUIRE(t.model
                .setThreadingPassesSetup(
                    { .cutDistance = 1.0,
                      .feedInfeed = 0.03,
                      .feedPerPass = 0.01,
                      .constantArea = false,
                      .compoundInfeed = false })
                .empty());
    const double zStart = t.model.getMultiPassRange().cutStart;
    t.model.multiPassGo();
    REQUIRE(t.model.multiPass().totalPasses() == 3);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (
        !(t.model.multiPass().state() == mgo::MultiPass::State::Cutting
          && t.model.isMotorRunning(1))) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        t.model.checkStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // During the first pass, the spindle's pulses stop for a moment (over ten
    // times the usual gap), then carry on as before: pulses were lost
    t.gpio.setRotaryEncoderDelayMicroseconds(5'000);
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
    t.gpio.setRotaryEncoderDelayMicroseconds(300);
    while (t.model.multiPass().inProgress()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        t.model.checkStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // It finished that pass, retracted and returned, then stopped there
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Idle);
    REQUIRE(t.model.multiPass().pass() == 1);
    REQUIRE(t.model.getWarning().find("lost pulses") != std::string::npos);
    REQUIRE(t.model.getIsAxis2Retracted());
    REQUIRE(t.model.motorPosition(1) == Approx(zStart).margin(0.0001));

    // Enter won't start them again (nor spring passes) on this thread
    t.model.multiPassGo();
    REQUIRE(!t.model.multiPass().inProgress());
    REQUIRE(!t.model.multiPassMovingToStart());
    REQUIRE(t.model.getWarning().find("lost pulses") != std::string::npos);

    // Choosing the thread again (e.g. for new work) clears it
    t.model.changeMode(mgo::Mode::Threading);
    REQUIRE(t.model
                .setThreadingPassesSetup(
                    { .cutDistance = 1.0, .feedInfeed = 0.03, .feedPerPass = 0.01 })
                .empty());
    // (From here, so Enter's move to the start just counts X as unretracted;
    // then Enter starts them)
    t.model.multiPassGo();
    REQUIRE(t.model.getWarning().empty());
    runUntilMoved(t);
    REQUIRE(!t.model.getIsAxis2Retracted());
    t.model.multiPassGo();
    REQUIRE(t.model.getWarning().empty());
    REQUIRE(t.model.multiPass().inProgress());
    t.model.stopAllMotors();
}

TEST_CASE("Model:   threading passes stop if a pass can't start", "[timing]")
{
    ThreadingTestModel t(300);
    REQUIRE(t.model
                .setThreadingPassesSetup(
                    { .cutDistance = 1.0, .feedInfeed = 0.02, .feedPerPass = 0.01 })
                .empty());
    t.model.setMotorSpeed(2, 100.0);
    // Too fast for Z to follow at this pitch (over 800 rpm)
    t.gpio.setRotaryEncoderDelayMicroseconds(50);
    REQUIRE(
        waitFor([&t] { return t.model.getRotaryEncoderRpm() > 1'000.f; }, std::chrono::seconds(5)));
    t.model.multiPassGo();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (t.model.multiPass().inProgress()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        t.model.checkStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Idle);
    INFO(t.model.getWarning());
    REQUIRE(t.model.getWarning().find("too fast") != std::string::npos);
}

TEST_CASE("MultiPass: unretracts before pausing")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.retract = true;
    plan.pause = true;
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    // (So the feed axis shows where the pass cut, and can be nudged)
    REQUIRE(
        machine.log
        == Log { "feed 4.9", "cut -10 at 40", "retract", "cut 0 at 1000", "unretract" });
    REQUIRE(!machine.isRetracted());
    REQUIRE(machine.feedPosition() == Approx(4.9));
}

TEST_CASE("MultiPass: moving the feed axis while paused")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = basicPlan();
    plan.pause = true;

    // With a step-over: the next pass steps on from where it was moved to
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.totalPasses() == 3);
    machine.m_feed = 4.85; // (nudged in 0.05)
    REQUIRE(mp.nextFeed() == Approx(0.1));
    mp.continueAfterPause();
    REQUIRE(machine.log.back() == "feed 4.75");
    REQUIRE(mp.fed() == Approx(0.25));
    // (One fewer pass to go now)
    REQUIRE(mp.totalPasses() == 2);
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(machine.feedPosition() == Approx(4.75));

    // With no step-over (repeating a cut): each pass is where it was moved to,
    // e.g. nudging in a little each time
    machine.log.clear();
    machine.m_feed = 5.0;
    plan.feedPerPass = 0.0;
    REQUIRE(mp.start(plan).empty());
    for (const double depth : { 4.98, 4.96 }) {
        machine.run(mp);
        REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
        machine.m_feed = depth;
        mp.continueAfterPause();
        REQUIRE(mp.state() == mgo::MultiPass::State::Cutting);
        REQUIRE(mp.fed() == Approx(5.0 - depth));
    }
    for (const auto& entry : machine.log) {
        REQUIRE(entry.starts_with("cut")); // (no feed moves of its own)
    }
    mp.stop("stopped");
}

TEST_CASE("Model:   nudging X while a multi-pass is paused")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 200.0);
    model.setMotorSpeed(2, 100.0);
    model.storePosition(1, 0.0);
    model.storePosition(2, 0.0);
    model.selectNextMemorySlot();
    model.storePosition(1, 0.2);
    model.storePosition(2, 0.05);
    model.selectPreviousMemorySlot();
    model.changeMode(mgo::Mode::MultiPass);
    REQUIRE(model
                .setMultiPassSetup(
                    { .startMemory = 0,
                      .cutEndMemory = 1,
                      .feedEndMemory = 1,
                      .feedPerPass = 0.01,
                      .pause = true,
                      .retract = true })
                .empty());
    model.multiPassGo();
    REQUIRE(model.multiPass().inProgress());
    // Not while cutting...
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::w, model));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (model.multiPass().state() != mgo::MultiPass::State::Paused) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        model.checkStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // ...but while paused (unretracted), X's nudges are allowed, except the
    // Alt ones (as releasing Alt stops everything)
    REQUIRE(!model.getIsAxis2Retracted());
    for (const int k : { mgo::key::w, mgo::key::W, mgo::key::s, mgo::key::S }) {
        REQUIRE(mgo::keyAllowedInCurrentMode(k, model));
    }
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::AltW, model));
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::a, model)); // (nor Z's)
    // (Z only moves between spring passes, in threading mode)
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::RIGHT, model));
    REQUIRE(!mgo::keyAllowedInCurrentMode(mgo::key::LEFT, model));
    model.stopAllMotors();
}

TEST_CASE("Model:   knurling is set up only in knurling mode, with a diameter")
{
    ThreadingTestModel t(300);
    const mgo::MultiPassSetup setup { .cutDistance = 1.0,
                                      .feedInfeed = 0.02,
                                      .feedPerPass = 0.01,
                                      .knurlStarts = 2,
                                      .knurlHelixAngleDeg = 80.0 };
    REQUIRE(!t.model.setKnurlingSetup(setup).empty());
    t.model.changeMode(mgo::Mode::Knurling);
    // (X isn't measured from the centre yet)
    REQUIRE(!t.model.setKnurlingSetup(setup).empty());
    REQUIRE(!t.model.getKnurlLeadMm());
    t.model.setPosition(2, 1.0);
    t.model.diameterIsSet();
    // (The first time, the dialog suggests the starts and angle)
    REQUIRE(t.model.knurlingDialogSetup().knurlStarts == 0);
    REQUIRE(!t.model.knurlingDialogSetup().knurlStartsChosen);
    REQUIRE(!t.model.knurlingDialogSetup().retract);
    auto bad = setup;
    bad.knurlStarts = 0;
    REQUIRE(!t.model.setKnurlingSetup(bad).empty());
    bad = setup;
    bad.knurlHelixAngleDeg = 90.0;
    REQUIRE(!t.model.setKnurlingSetup(bad).empty());
    REQUIRE(t.model.setKnurlingSetup(setup).empty());
    REQUIRE(t.model.getKnurlLeadMm() == Approx(mgo::knurlLeadMm(2.0, 80.0)));
    REQUIRE(t.model.activeMultiPassSetup().knurlStarts == 2);
    // Afterwards, as last time
    REQUIRE(t.model.knurlingDialogSetup().knurlStarts == 2);
    // Leaving the mode clears it
    t.model.changeMode(mgo::Mode::None);
    REQUIRE(!t.model.getKnurlLeadMm());
}

TEST_CASE("Model:   knurling passes, each start there and back, locked to the spindle", "[timing]")
{
    ThreadingTestModel t(300);
    REQUIRE(waitFor([&t] { return !t.model.isMotorRunning(1); }, std::chrono::seconds(5)));
    t.model.checkStatus();
    t.model.changeMode(mgo::Mode::Knurling);
    t.model.setMotorSpeed(2, 100.0);
    t.model.setPosition(2, 1.0);
    t.model.diameterIsSet();
    // Ø 2 at 80 degrees: a lead of 1.108 mm. Z 1 mm, X in 0.02 by 0.01: two
    // passes of two starts
    REQUIRE(t.model
                .setKnurlingSetup(
                    { .cutDistance = 1.0,
                      .feedInfeed = 0.02,
                      .feedPerPass = 0.01,
                      .knurlStarts = 2,
                      .knurlHelixAngleDeg = 80.0 })
                .empty());
    const double lead = *t.model.getKnurlLeadMm();
    REQUIRE(lead == Approx(1.108).epsilon(0.001));
    const double stepsPerPulse = lead * 1'000.0 / 700.0;
    const double zStart = t.model.getMultiPassRange().cutStart;
    const double xEnd = t.model.getMultiPassRange().feedEnd;
    t.model.multiPassGo();
    REQUIRE(t.model.getWarning().empty());
    REQUIRE(t.model.multiPass().inProgress());
    REQUIRE(t.model.multiPass().plan().cutBack);
    REQUIRE(!t.model.multiPass().plan().retract);
    REQUIRE(t.model.multiPass().plan().starts == 2);
    REQUIRE(t.model.multiPass().totalPasses() == 2);

    // Where each cut started (as in the threading passes' test, from Z's
    // steps during the cut, keeping the earliest), by pass, the start's
    // number in the pass (they're cut in whichever order comes round
    // first), and way. Each start is at a whole revolution, or half a
    // revolution (350 pulses) on from one
    const long startStep = t.model.motorStep(1);
    std::map<std::tuple<int, int, bool>, int64_t> cutStarts;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (t.model.multiPass().inProgress()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        t.model.checkStatus();
        const auto state = t.model.multiPass().state();
        const bool back = state == mgo::MultiPass::State::CuttingBack;
        if (state != mgo::MultiPass::State::Cutting && !back) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        const auto key
            = std::make_tuple(t.model.multiPass().pass(), t.model.multiPass().startNumber(), back);
        // (The position, which Z follows: see pulsesWhenZStarts())
        const double position = t.model.getSpindlePosition();
        // (Back from the end, 1000 steps from the start)
        const long fromStart = std::abs(t.model.motorStep(1) - startStep);
        const long steps = back ? 1'000 - fromStart : fromStart;
        if (steps > 50 && steps < 950) {
            const int64_t started
                = std::llround(position - static_cast<double>(steps) / stepsPerPulse);
            if (!cutStarts.contains(key) || started < cutStarts[key]) {
                cutStarts[key] = started;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    INFO(t.model.multiPass().message());
    INFO(t.model.getWarning());
    REQUIRE(t.model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(cutStarts.size() == 8);
    // (By pass and way: the offsets used, which must be each start's once)
    std::map<std::pair<int, bool>, std::set<int64_t>> offsets;
    for (const auto& [key, pulses] : cutStarts) {
        const auto& [pass, start, back] = key;
        INFO(
            "Pass " << pass << ", start " << start << (back ? " back" : " there")
                    << " started at pulse " << pulses);
        const bool whole = ThreadingTestModel::pulsesFromWholeRev(pulses) <= 10;
        const bool half = ThreadingTestModel::pulsesFromWholeRev(pulses - 350) <= 10;
        REQUIRE((whole || half));
        offsets[{ pass, back }].insert(whole ? 0 : 350);
    }
    for (const auto& [passAndWay, used] : offsets) {
        INFO("Pass " << passAndWay.first << (passAndWay.second ? " back" : " there"));
        REQUIRE(used == std::set<int64_t> { 0, 350 });
    }
    REQUIRE(t.model.motorPosition(1) == Approx(zStart).margin(0.0001));
    REQUIRE(t.model.motorPosition(2) == Approx(xEnd).margin(0.0001));
    REQUIRE(!t.model.getIsAxis2Retracted());
    REQUIRE(t.model.getWarning().empty());
    REQUIRE(t.model.getMode() == mgo::Mode::Knurling);
}

TEST_CASE("Model:   knurling's spindle may turn slower than threading's", "[timing]")
{
    ThreadingTestModel t(300);
    // About 20 rpm: too slow for threading, but not for knurling. (The mock
    // spindle slows at once, which looks like lost pulses, so this is before
    // choosing the mode, which clears that)
    t.gpio.setRotaryEncoderDelayMicroseconds(4'000);
    REQUIRE(
        waitFor([&t] { return t.model.getRotaryEncoderRpm() < 25.f; }, std::chrono::seconds(5)));
    t.model.checkStatus();
    t.model.changeMode(mgo::Mode::Knurling);
    REQUIRE(t.model.minimumSpindleRpm() == Approx(mgo::Model::KNURLING_MIN_SPINDLE_RPM));
    t.model.setPosition(2, 5.0);
    t.model.diameterIsSet();
    // Ø 10 at 45 degrees: a lead of 31.4 mm, so the spindle may turn at up to
    // 800 / 31.4, about 25 rpm
    REQUIRE(t.model
                .setKnurlingSetup(
                    { .cutDistance = 1.0,
                      .feedInfeed = 0.02,
                      .feedPerPass = 0.01,
                      .knurlStarts = 30,
                      .knurlHelixAngleDeg = 45.0 })
                .empty());
    REQUIRE(
        t.model.spindlePassSpeedLimit() / *t.model.getKnurlLeadMm() == Approx(25.5).margin(0.1));
    t.model.multiPassGo();
    INFO(t.model.getWarning());
    REQUIRE(t.model.multiPass().inProgress());
    REQUIRE(t.model.getWarning().empty());
    t.model.stopAllMotors();
    t.model.changeMode(mgo::Mode::Threading);
    REQUIRE(t.model.minimumSpindleRpm() == Approx(30.f));
}

TEST_CASE("Model:   a quadrature scale on axis 2 needs its pins set")
{
    {
        // (Axis 1's default to GPIO 5 and 6, which a second scale would share)
        TestConfigReader config({ { "Axis2Scale", "quadrature" } });
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(!model.hasScale(2));
    }
    {
        TestConfigReader config(
            { { "Axis2Scale", "quadrature" },
              { "Axis2ScaleGpioPinA", "13" },
              { "Axis2ScaleGpioPinB", "19" } });
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(model.hasScale(2));
        REQUIRE(!model.hasScale(1));
    }
}

TEST_CASE("Model:   faster and slower step finely at low speeds, coarsely above")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();

    // Axis 1: by 1 below 20, then by 20
    model.setMotorSpeed(1, 18.0);
    model.speedIncrease(1);
    REQUIRE(model.motorSpeed(1) == Approx(19.0));
    model.speedIncrease(1);
    model.speedIncrease(1);
    REQUIRE(model.motorSpeed(1) == Approx(40.0));
    model.speedDecrease(1);
    model.speedDecrease(1);
    REQUIRE(model.motorSpeed(1) == Approx(19.0));
    model.setMotorSpeed(1, 2.0);
    model.speedDecrease(1);
    REQUIRE(model.motorSpeed(1) == Approx(1.0));
    model.speedDecrease(1); // (no lower)
    REQUIRE(model.motorSpeed(1) == Approx(1.0));

    // Axis 2: by 2 below 10, then by 10
    model.setMotorSpeed(2, 6.0);
    model.speedIncrease(2);
    REQUIRE(model.motorSpeed(2) == Approx(8.0));
    model.speedIncrease(2);
    model.speedIncrease(2);
    REQUIRE(model.motorSpeed(2) == Approx(20.0));
    model.speedDecrease(2);
    model.speedDecrease(2);
    REQUIRE(model.motorSpeed(2) == Approx(8.0));
    model.setMotorSpeed(2, 3.0);
    model.speedDecrease(2);
    REQUIRE(model.motorSpeed(2) == Approx(1.0));
    model.speedDecrease(2); // (no lower)
    REQUIRE(model.motorSpeed(2) == Approx(1.0));
}

TEST_CASE("Model:   a move's time to go, from its distance left and its speed")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    REQUIRE(runUntilStopped(model));
    // Stopped: none
    REQUIRE(!model.axisSecondsToGo(1));
    REQUIRE(!model.axisSecondsToGo(2));

    // 10 mm at 10 mm/min is a minute (less the little it's gone already)
    model.setMotorSpeed(1, 10.0);
    model.goToOffset(1, 10.0);
    REQUIRE(model.isMotorRunning(1));
    REQUIRE(model.axisSecondsToGo(1));
    REQUIRE(*model.axisSecondsToGo(1) == Approx(60.0).epsilon(0.05));
    REQUIRE(!model.axisSecondsToGo(2));
    model.stopAllMotors();
    REQUIRE(runUntilStopped(model));
    REQUIRE(!model.axisSecondsToGo(1));

    // A jog has no end, so none
    model.move(2, mgo::AxisDirection::Forward);
    REQUIRE(model.isMotorRunning(2));
    REQUIRE(!model.axisSecondsToGo(2));
    model.stopAllMotors();
    REQUIRE(runUntilStopped(model));
}

TEST_CASE("Model:   faster goes up to the axis's maximum, and no further")
{
    // Axis1MaxMotorRpm defaults to 1000. (It's compared with the speed, as
    // it always has been, though it's in rpm: see "Rapids use the maximum
    // rpm as mm/min" in TODO.md. Axis 2's motor stops at 800 here anyway)
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 990.0);
    model.speedIncrease(1);
    REQUIRE(model.motorSpeed(1) == Approx(1'000.0));
    model.speedIncrease(1);
    REQUIRE(model.motorSpeed(1) == Approx(1'000.0));
}

TEST_CASE("Model:   speed presets, and threading leaving axis 1's speed alone")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.selectSpeedPreset(1, 3);
    REQUIRE(model.motorSpeed(1) == Approx(100.0)); // (Axis1SpeedPreset3's default)
    model.selectSpeedPreset(2, 4);
    REQUIRE(model.motorSpeed(2) == Approx(80.0)); // (Axis2SpeedPreset4's default)
    REQUIRE(mgo::Model::speedPreset(config, 1, 5) == Approx(1'000.0));
    REQUIRE(mgo::Model::speedPreset(config, 2, 1) == Approx(5.0));

    // Threading: the spindle sets axis 1's speed, and the presets are off
    // for both; axis 2's faster and slower still work
    model.changeMode(mgo::Mode::Threading);
    const double z = model.motorSpeed(1);
    model.speedIncrease(1);
    model.speedDecrease(1);
    model.speedDecrease(1);
    model.selectSpeedPreset(1, 1);
    REQUIRE(model.motorSpeed(1) == Approx(z));
    model.selectSpeedPreset(2, 1);
    REQUIRE(model.motorSpeed(2) == Approx(80.0));
    model.speedIncrease(2);
    REQUIRE(model.motorSpeed(2) == Approx(90.0));
}

TEST_CASE("Model:   leaving threading mode resets Z's speed")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.changeMode(mgo::Mode::Threading);
    model.setMotorSpeed(1, 500.0);
    model.changeMode(mgo::Mode::None);
    REQUIRE(model.motorSpeed(1) == Approx(40.0)); // (Axis1SpeedPreset2)
    // (Other modes leave it alone)
    model.changeMode(mgo::Mode::MultiPass);
    model.setMotorSpeed(1, 70.0);
    model.changeMode(mgo::Mode::None);
    REQUIRE(model.motorSpeed(1) == Approx(70.0));
}

TEST_CASE("Model:   X's retraction direction from the config")
{
    mgo::MockGpio gpio(false);
    {
        TestConfigReader config({ { "Axis2RetractionDirection", "inwards" } });
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(model.getRetractionDirection() == mgo::XDirection::Inwards);
    }
    {
        TestConfigReader config({ { "Axis2RetractionDirection", "sideways" } });
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(model.getRetractionDirection() == mgo::XDirection::Outwards);
    }
    {
        mgo::MockConfigReader config;
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(model.getRetractionDirection() == mgo::XDirection::Outwards);
    }
}

// ===== The current feature =====

namespace {

// testPositions(), with the feature set: the work's end at Z 0, its surface
// at X 7.5 (so 15 diameter). (Into the work is -X)
mgo::MultiPassPositions featurePositions()
{
    mgo::MultiPassPositions p = testPositions();
    p.featureWorkEnd = 0.0;
    p.featureFeed = 7.5;
    p.featureClearance = 0.5;
    return p;
}

TestConfigReader featureConfig()
{
    return TestConfigReader({ { "CurrentFeature", "true" } });
}

} // end anonymous namespace

TEST_CASE("MultiPass: a start from the feature")
{
    // Z towards the chuck (-): the start is off the work's end the other way
    mgo::MultiPassSetup setup { .startFeature = true, .cutDistance = -20.0, .feedInfeed = 0.5 };
    auto r = mgo::resolveMultiPass(setup, featurePositions());
    REQUIRE(r.error.empty());
    REQUIRE(r.range.cutStart == Approx(0.5));
    REQUIRE(r.range.cutEnd == Approx(-20.0)); // (the distance is from the work's end)
    REQUIRE(r.range.feedStart == Approx(7.5));
    REQUIRE(r.range.feedEnd == Approx(7.0));

    // The other way
    setup.cutDistance = 20.0;
    r = mgo::resolveMultiPass(setup, featurePositions());
    REQUIRE(r.range.cutStart == Approx(-0.5));
    REQUIRE(r.range.cutEnd == Approx(20.0));

    // To a shoulder in a memory slot (Mem 1, Z 2): the direction is from that
    setup = { .startFeature = true, .cutEndMemory = 0, .feedInfeed = 0.5 };
    r = mgo::resolveMultiPass(setup, featurePositions());
    REQUIRE(r.error.empty());
    REQUIRE(r.range.cutStart == Approx(-0.5));
    REQUIRE(r.range.cutEnd == Approx(2.0));

    // A different clearance
    auto positions = featurePositions();
    positions.featureClearance = 1.0;
    r = mgo::resolveMultiPass(setup, positions);
    REQUIRE(r.range.cutStart == Approx(-1.0));

    // Can't be used without the feature (both values), or ending at the work's end
    positions = featurePositions();
    positions.featureWorkEnd.reset();
    REQUIRE(!mgo::resolveMultiPass(setup, positions).error.empty());
    positions = featurePositions();
    positions.featureFeed.reset();
    REQUIRE(!mgo::resolveMultiPass(setup, positions).error.empty());
    setup = { .startFeature = true, .cutDistance = 0.0 };
    REQUIRE(
        mgo::resolveMultiPass(setup, featurePositions()).error == "The Z end is at the work's end");
}

TEST_CASE("MultiPass: the dialog starts from the feature, if it's set")
{
    mgo::MultiPassSetup previous { .cutDistance = -7.0 };
    // At Mem 2: a memory slot still comes first
    auto s = mgo::defaultMultiPassSetup(previous, featurePositions());
    REQUIRE(s.startMemory == 1u);
    REQUIRE(!s.startFeature);
    // Elsewhere: the feature
    auto positions = featurePositions();
    positions.cutHere = 11.0;
    s = mgo::defaultMultiPassSetup(previous, positions);
    REQUIRE(!s.startMemory);
    REQUIRE(s.startFeature);
    // Not without the feature (even if used last time)
    positions.featureWorkEnd.reset();
    previous.startFeature = true;
    s = mgo::defaultMultiPassSetup(previous, positions);
    REQUIRE(!s.startFeature);
}

TEST_CASE("Model:   the current feature is off unless enabled")
{
    mgo::MockConfigReader config;
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    REQUIRE(!model.currentFeatureEnabled());
    model.setPosition(2, 7.5);
    model.diameterIsSet();
    model.markWorkEnd();
    REQUIRE(!model.getFeatureDiameterMm());
    REQUIRE(!model.getWorkEndZ());
    REQUIRE(!model.recordFeatureDiameter());
    REQUIRE(model.getWarning().empty());
    REQUIRE(!model.multiPassPositions().featureFeed);
    // Nor in the menu
    for (const auto& c : mgo::buildCommands(config)) {
        REQUIRE(c.category != "Feature");
    }
}

TEST_CASE("Model:   setting and clearing the current feature")
{
    auto config = featureConfig();
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    REQUIRE(model.currentFeatureEnabled());
    REQUIRE(!model.getFeatureDiameterMm());
    REQUIRE(!model.getWorkEndZ());

    // Its diameter needs X set as a diameter
    REQUIRE(!model.recordFeatureDiameter());
    REQUIRE(!model.getWarning().empty());

    // Setting the diameter records it, and moving X doesn't change it
    model.setPosition(2, 7.5);
    model.diameterIsSet();
    REQUIRE(model.getFeatureDiameterMm() == Approx(15.0));
    model.setMotorSpeed(2, 100.0);
    model.goToPosition(2, 5.0);
    model.waitForMotor(2);
    REQUIRE(model.getDiameterMm() == Approx(10.0).margin(0.01));
    REQUIRE(model.getFeatureDiameterMm() == Approx(15.0));
    // ...until recorded again
    REQUIRE(model.recordFeatureDiameter());
    REQUIRE(model.getFeatureDiameterMm() == Approx(10.0).margin(0.01));

    // The work's end is Z here
    model.setMotorSpeed(1, 100.0);
    model.goToPosition(1, 3.0);
    model.waitForMotor(1);
    model.markWorkEnd();
    REQUIRE(model.getWorkEndZ() == Approx(3.0).margin(0.01));
    const auto positions = model.multiPassPositions();
    REQUIRE(positions.featureWorkEnd == Approx(3.0).margin(0.01));
    REQUIRE(positions.featureFeed == Approx(5.0).margin(0.01));
    REQUIRE(positions.featureClearance == Approx(0.5));

    // Each axis's value goes when its position does
    model.zero(1);
    REQUIRE(!model.getWorkEndZ());
    REQUIRE(model.getFeatureDiameterMm());
    model.zero(2);
    REQUIRE(!model.getFeatureDiameterMm());

    model.setPosition(2, 7.5);
    model.diameterIsSet();
    model.setPosition(2, 7.0); // (not as a diameter)
    REQUIRE(!model.getFeatureDiameterMm());

    // Clearing it
    model.setPosition(2, 7.5);
    model.diameterIsSet();
    model.markWorkEnd();
    model.clearFeature();
    REQUIRE(!model.getFeatureDiameterMm());
    REQUIRE(!model.getWorkEndZ());
}

TEST_CASE("Model:   a motor fault clears that axis's part of the current feature")
{
    TestConfigReader config(
        { { "CurrentFeature", "true" },
          { "Axis1AlarmPin", "17" },
          { "Axis1AlarmActiveLevel", "low" } });
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setPosition(2, 7.5);
    model.diameterIsSet();
    model.markWorkEnd();
    gpio.setInputPinLevel(ALARM_PIN, mgo::PinState::low);
    model.setMotorSpeed(1, 100.0);
    model.goToPosition(1, 1.0);
    REQUIRE(waitFor([&] {
        model.checkStatus();
        return !model.getFaultMessage().empty();
    }));
    REQUIRE(!model.getWorkEndZ());
    REQUIRE(model.getFeatureDiameterMm() == Approx(15.0));
}

TEST_CASE("Model:   a multi-pass from the work's end sets the feature's diameter")
{
    auto config = featureConfig();
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 200.0);
    model.setMotorSpeed(2, 100.0);
    // The work's end at Z 0, 1.0 diameter (X 0.5)
    model.setPosition(2, 0.5);
    model.diameterIsSet();
    model.markWorkEnd();

    // From the feature: Z 0.2 into the work (-Z), X in by 0.02
    model.changeMode(mgo::Mode::MultiPass);
    REQUIRE(model
                .setMultiPassSetup(
                    { .startFeature = true,
                      .cutDistance = -0.2,
                      .feedInfeed = 0.02,
                      .feedPerPass = 0.01 })
                .empty());
    REQUIRE(model.getMultiPassRange().cutStart == Approx(0.5));
    model.multiPassGo(); // (to the start)
    REQUIRE(runUntilAtStart(model));
    model.multiPassGo();
    REQUIRE(model.multiPass().inProgress());
    REQUIRE(runUntilStopped(model));
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(model.getFeatureDiameterMm() == Approx(0.96).margin(0.0001));

    // Part way along (starting in the work, from Z -0.1): it's unchanged
    model.goToPosition(1, -0.1);
    model.waitForMotor(1);
    REQUIRE(
        model.setMultiPassSetup({ .cutDistance = -0.1, .feedInfeed = 0.02, .feedPerPass = 0.02 })
            .empty());
    model.multiPassGo();
    REQUIRE(model.multiPass().inProgress());
    REQUIRE(runUntilStopped(model));
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(model.motorPosition(2) == Approx(0.46).margin(0.0001));
    REQUIRE(model.getFeatureDiameterMm() == Approx(0.96).margin(0.0001));
}

TEST_CASE("Commands: the current feature's")
{
    auto config = featureConfig();
    const auto commands = mgo::buildCommands(config);
    const auto find = [&commands](int k) {
        return std::find_if(
            commands.begin(), commands.end(), [k](const mgo::Command& c) { return c.key == k; });
    };
    REQUIRE(find(mgo::key::a1_e) != commands.end());
    REQUIRE(find(mgo::key::a2_d) != commands.end());
    REQUIRE(find(mgo::key::clearFeature) != commands.end());
    REQUIRE(find(mgo::key::clearFeature)->category == "Feature");
    REQUIRE(mgo::categoryHotkey("Feature") == 'f');
    REQUIRE(mgo::shortcutText(mgo::key::a1_e, config) == "z e");
    REQUIRE(mgo::shortcutText(mgo::key::a2_d, config) == "x d");
    REQUIRE(mgo::shortcutText(mgo::key::clearFeature, config).empty()); // (menu only)
    // Clear (menu only) isn't among the keys following a leader
    for (const auto mode : { mgo::KeyMode::Axis1, mgo::KeyMode::Axis2, mgo::KeyMode::AxisAll }) {
        for (const auto* c : mgo::commandsForLeader(commands, mode)) {
            REQUIRE(c->key != mgo::key::clearFeature);
        }
    }

    // What's available depends on the model
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    REQUIRE(!mgo::isAvailable(*find(mgo::key::a2_d), model));
    REQUIRE(!mgo::isAvailable(*find(mgo::key::clearFeature), model));
    model.setPosition(2, 7.5);
    model.diameterIsSet();
    REQUIRE(mgo::isAvailable(*find(mgo::key::a2_d), model));
    REQUIRE(mgo::isAvailable(*find(mgo::key::clearFeature), model));
}

namespace {

// A model with the current feature: the work's end at Z 0, 1.0 diameter
// (X 0.5)
struct FeatureModel {
    TestConfigReader config;
    mgo::MockGpio gpio { false };
    mgo::Model model { gpio, config };
    explicit FeatureModel(std::map<std::string, std::string> extra = {})
        : config([&extra] {
            extra["CurrentFeature"] = "true";
            return extra;
        }())
    {
        model.initialise();
        model.setMotorSpeed(1, 200.0);
        model.setMotorSpeed(2, 100.0);
        model.setPosition(2, 0.5);
        model.diameterIsSet();
        model.markWorkEnd();
    }
    // X's position this far deeper into the work than the feature's surface
    double deeper(double mm)
    {
        return 0.5 + model.multiPassPositions().feedIntoWork * mm;
    }
    void moveTo(double z, double x)
    {
        model.goToPosition(1, z);
        model.goToPosition(2, x);
        REQUIRE(runUntilStopped(model));
    }
};

} // end anonymous namespace

TEST_CASE("Model:   where the work's end is, clear of it or exactly")
{
    FeatureModel f;
    REQUIRE(f.model.featureWorkEndTarget(false) == Approx(0.0));
    // Away from the chuck, which is -Z unless set otherwise
    REQUIRE(f.model.featureWorkEndTarget(true) == Approx(0.5));
    FeatureModel other({ { "Axis1TowardsChuck", "positive" }, { "FeatureStartClearance", "1" } });
    REQUIRE(other.model.featureWorkEndTarget(true) == Approx(-1.0));
    other.model.clearWorkEnd();
    REQUIRE(!other.model.featureWorkEndTarget(true));
}

TEST_CASE("Model:   going to the feature's start, X clear of the work while Z moves")
{
    FeatureModel f;
    // Part way along, deeper than the feature's surface
    f.moveTo(-0.3, f.deeper(0.2));
    REQUIRE(f.model.featureGoToAllowed());
    const double intoWork = f.model.multiPassPositions().feedIntoWork;
    f.model.featureGoToStart(true);
    REQUIRE(f.model.getWarning().empty());
    REQUIRE(f.model.isMotionSequenceRunning());
    bool zMovedWithXOut = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (f.model.isMotionSequenceRunning()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        f.model.checkStatus();
        if (f.model.isMotorRunning(1)) {
            // (Further out than the surface)
            zMovedWithXOut = zMovedWithXOut && (f.model.motorPosition(2) - 0.5) * intoWork < 0.0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(runUntilStopped(f.model));
    REQUIRE(zMovedWithXOut);
    REQUIRE(f.model.motorPosition(1) == Approx(0.5).margin(0.0001));
    REQUIRE(f.model.motorPosition(2) == Approx(0.5).margin(0.0001));
    REQUIRE(!f.model.getIsAxis2Retracted());

    // At the end exactly
    f.moveTo(-0.3, f.deeper(0.2));
    f.model.featureGoToStart(false);
    REQUIRE(runUntilStopped(f.model));
    REQUIRE(f.model.motorPosition(1) == Approx(0.0).margin(0.0001));
    REQUIRE(f.model.motorPosition(2) == Approx(0.5).margin(0.0001));
}

TEST_CASE("Model:   X to the feature's diameter, or Z to the work's end")
{
    FeatureModel f;
    // X only
    f.moveTo(-0.3, f.deeper(0.2));
    f.model.featureGoToDiameter();
    REQUIRE(runUntilStopped(f.model));
    REQUIRE(f.model.motorPosition(1) == Approx(-0.3).margin(0.0001));
    REQUIRE(f.model.motorPosition(2) == Approx(0.5).margin(0.0001));

    // Z only, but not with X deeper than the surface
    f.moveTo(-0.3, f.deeper(0.2));
    f.model.featureGoToWorkEnd(true);
    REQUIRE(f.model.getWarning().find("clear of the work") != std::string::npos);
    REQUIRE(runUntilStopped(f.model));
    REQUIRE(f.model.motorPosition(1) == Approx(-0.3).margin(0.0001));
    // On the surface, or further out, it goes (and X stays put)
    f.moveTo(-0.3, 0.5);
    f.model.featureGoToWorkEnd(true);
    REQUIRE(f.model.getWarning().empty());
    REQUIRE(runUntilStopped(f.model));
    REQUIRE(f.model.motorPosition(1) == Approx(0.5).margin(0.0001));
    REQUIRE(f.model.motorPosition(2) == Approx(0.5).margin(0.0001));
    f.moveTo(-0.3, f.deeper(-0.2));
    f.model.featureGoToWorkEnd(false);
    REQUIRE(runUntilStopped(f.model));
    REQUIRE(f.model.motorPosition(1) == Approx(0.0).margin(0.0001));
    REQUIRE(f.model.motorPosition(2) == Approx(f.deeper(-0.2)).margin(0.0001));
}

TEST_CASE("Model:   going to the feature needs it, and isn't allowed in some modes")
{
    FeatureModel f;
    f.model.changeMode(mgo::Mode::Threading);
    REQUIRE(!f.model.featureGoToAllowed());
    f.model.changeMode(mgo::Mode::Taper);
    REQUIRE(!f.model.featureGoToAllowed());
    f.model.changeMode(mgo::Mode::None);
    REQUIRE(f.model.featureGoToAllowed());

    // The menu's items are available only with what they go to
    const auto commands = mgo::buildCommands(f.config);
    const auto available = [&](int k) {
        const auto it = std::find_if(
            commands.begin(), commands.end(), [k](const mgo::Command& c) { return c.key == k; });
        REQUIRE(it != commands.end());
        return mgo::isAvailable(*it, f.model);
    };
    REQUIRE(available(mgo::key::featureStart));
    REQUIRE(available(mgo::key::featureEndExact));
    f.model.clearWorkEnd();
    REQUIRE(!available(mgo::key::featureStart));
    REQUIRE(!available(mgo::key::featureEnd));
    REQUIRE(available(mgo::key::featureDiameter));
    f.model.featureGoToStart(true);
    REQUIRE(!f.model.getWarning().empty());
    REQUIRE(!f.model.isMotionSequenceRunning());
}

namespace {

// Gear cutting's plan: four teeth, the depth (0.2) fed by hand, 0.1 per pass
mgo::MultiPassPlan indexedPlan()
{
    mgo::MultiPassPlan plan = basicPlan();
    plan.feedManual = true;
    plan.feedStart = 0.0;
    plan.feedEnd = 0.2;
    plan.feedPerPass = 0.1;
    plan.starts = 4;
    plan.indexPerStart = 90.0;
    plan.indexStart = 0.0;
    return plan;
}

} // end anonymous namespace

TEST_CASE("MultiPass: indexing, each start indexed and cut before feeding in, always forwards")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    REQUIRE(mp.start(indexedPlan()).empty());
    REQUIRE(mp.indexes());
    // (Paused first, for the user to feed in for the first pass)
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    REQUIRE(!mp.pausedBetweenStarts());
    REQUIRE(mp.nextFeed() == Approx(0.1));
    REQUIRE(mp.totalPasses() == 2);
    mp.continueAfterPause();
    // The first start is indexed to as well, where the index axis already
    // is (the machine takes up its backlash)
    REQUIRE(mp.state() == mgo::MultiPass::State::Indexing);
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    REQUIRE(mp.pass() == 1);
    REQUIRE(
        machine.log
        == Log { "index 0",
                 "cut -10 at 40",
                 "cut 0 at 1000",
                 "index 90",
                 "cut -10 at 40",
                 "cut 0 at 1000",
                 "index 180",
                 "cut -10 at 40",
                 "cut 0 at 1000",
                 "index 270",
                 "cut -10 at 40",
                 "cut 0 at 1000" });
    machine.log.clear();
    // The second pass carries on round, rather than going back to 0, then
    // it goes on round to where the first tooth was
    mp.continueAfterPause();
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(mp.pass() == 2);
    REQUIRE(mp.fed() == Approx(0.2));
    REQUIRE(machine.log.at(0) == "index 360");
    REQUIRE(machine.log.at(9) == "index 630");
    REQUIRE(machine.log.back() == "index 720");
    REQUIRE(machine.indexPosition() == Approx(720.0));
}

TEST_CASE("MultiPass: indexing, a pause asked for is before the next start")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = indexedPlan();
    plan.indexStart = 10.0;
    machine.m_index = 10.0;
    REQUIRE(mp.start(plan).empty());
    mp.continueAfterPause();
    machine.finishMoves();
    mp.update();
    REQUIRE(mp.state() == mgo::MultiPass::State::Cutting);
    // (With a manual feed, only when indexing)
    mp.togglePauseRequest();
    REQUIRE(mp.pauseRequested());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Paused);
    REQUIRE(mp.pausedBetweenStarts());
    REQUIRE(mp.startNumber() == 1);
    // (Nothing to feed in)
    REQUIRE(mp.nextFeed() == Approx(0.0));
    machine.log.clear();
    mp.continueAfterPause();
    REQUIRE(!mp.pausedBetweenStarts());
    REQUIRE(mp.startNumber() == 2);
    REQUIRE(machine.log == Log { "index 100" });
    REQUIRE(mp.pass() == 1);
}

TEST_CASE("MultiPass: indexing stops if the index stops short")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    REQUIRE(mp.start(indexedPlan()).empty());
    mp.continueAfterPause();
    machine.run(mp);
    machine.indexStopsAt = 45.0;
    mp.continueAfterPause();
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Idle);
    REQUIRE(mp.message() == "The index stopped short");
}

TEST_CASE("MultiPass: indexing needs the index axis at its start, and no threading or retract")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = indexedPlan();
    plan.indexStart = 5.0;
    REQUIRE(mp.start(plan) == "The index axis isn't at its start");
    REQUIRE(!mp.inProgress());

    plan = indexedPlan();
    plan.cut = mgo::MultiPassCut::Thread;
    plan.feedManual = false;
    plan.retract = true;
    REQUIRE(mp.start(plan) == "Can't index while threading");

    plan = indexedPlan();
    plan.feedManual = false;
    plan.retract = true;
    REQUIRE(mp.start(plan) == "Can't retract while indexing");

    // (Several starts without threading or indexing)
    plan = indexedPlan();
    plan.indexPerStart = 0.0;
    REQUIRE(mp.start(plan) == "Only threading or indexed passes can have several starts");
}

TEST_CASE("Gear cutting: the depth, blank, cutter, and passes")
{
    REQUIRE(mgo::gearWholeDepthMm(1.0) == Approx(2.157));
    REQUIRE(mgo::gearWholeDepthMm(0.5) == Approx(1.0785));
    REQUIRE(mgo::gearBlankDiameterMm(1.0, 20) == Approx(22.0));
    REQUIRE(mgo::gearBlankDiameterMm(0.5, 30) == Approx(16.0));
    REQUIRE(mgo::gearCutterNumber(11) == 0);
    REQUIRE(mgo::gearCutterNumber(12) == 8);
    REQUIRE(mgo::gearCutterNumber(13) == 8);
    REQUIRE(mgo::gearCutterNumber(14) == 7);
    REQUIRE(mgo::gearCutterNumber(20) == 6);
    REQUIRE(mgo::gearCutterNumber(21) == 5);
    REQUIRE(mgo::gearCutterNumber(34) == 4);
    REQUIRE(mgo::gearCutterNumber(35) == 3);
    REQUIRE(mgo::gearCutterNumber(134) == 2);
    REQUIRE(mgo::gearCutterNumber(135) == 1);
    REQUIRE(mgo::gearCutterNumber(500) == 1);
    // 2.157 in 0.5s: five passes, the last 0.157
    REQUIRE(mgo::gearPassCount({ .depth = 2.157, .depthPerPass = 0.5 }) == 5);
    REQUIRE(mgo::gearPassCount({ .depth = 1.0, .depthPerPass = 1.0 }) == 1);
    REQUIRE(mgo::gearPassCount({ .depth = 1.0, .depthPerPass = 0.0 }) == 0);
}

TEST_CASE("Gear cutting: the cut's start and end")
{
    mgo::MultiPassPositions p;
    p.cutHere = 10.0;
    p.cutMemory = { 5.0, std::nullopt, -30.0 };
    mgo::GearSetup setup {
        .module = 1.0, .teeth = 20, .cutDistance = -40.0, .depth = 2.157, .depthPerPass = 0.5
    };
    auto r = mgo::resolveGearCut(setup, p);
    REQUIRE(r.error.empty());
    REQUIRE(r.cutStart == Approx(10.0));
    REQUIRE(r.cutEnd == Approx(-30.0));

    setup.cutStartMemory = 0;
    setup.cutEndMemory = 2;
    r = mgo::resolveGearCut(setup, p);
    REQUIRE(r.error.empty());
    REQUIRE(r.cutStart == Approx(5.0));
    REQUIRE(r.cutEnd == Approx(-30.0));

    setup.cutEndMemory = 1;
    REQUIRE(mgo::resolveGearCut(setup, p).error == "Mem 2 has no X position");
    setup.cutEndMemory = 0;
    REQUIRE(mgo::resolveGearCut(setup, p).error == "The X start and end are the same");
    setup.cutEndMemory = 2;
    setup.teeth = 0;
    REQUIRE(mgo::resolveGearCut(setup, p).error == "The number of teeth must be from 1 to 999");
    setup.teeth = 20;
    setup.module = 0.0;
    REQUIRE(mgo::resolveGearCut(setup, p).error == "The module must be more than 0");
    setup.module = 1.0;
    setup.depthPerPass = 0.0;
    REQUIRE(mgo::resolveGearCut(setup, p).error == "The depth per pass must be more than 0");
}

TEST_CASE("Gear cutting: the dialog's defaults")
{
    mgo::MultiPassPositions p;
    p.cutHere = 5.0;
    p.cutMemory = { 5.0, std::nullopt, -30.0 };
    // The first time: from the slot X is at, to the next slot set, and the
    // whole depth for the module
    mgo::GearSetup setup = mgo::defaultGearSetup({ .module = 0.5 }, p);
    REQUIRE(setup.cutStartMemory == 0);
    REQUIRE(setup.cutEndMemory == 2);
    REQUIRE(setup.depth == Approx(1.0785));
    // Away from the slots: from here, by a distance; a depth typed is kept
    p.cutHere = 7.0;
    setup = mgo::defaultGearSetup(
        { .module = 0.5, .teeth = 30, .cutDistance = -20.0, .depth = 1.2 }, p);
    REQUIRE(!setup.cutStartMemory);
    REQUIRE(!setup.cutEndMemory);
    REQUIRE(setup.cutDistance == Approx(-20.0));
    REQUIRE(setup.depth == Approx(1.2));
    REQUIRE(setup.teeth == 30);
}

namespace {

// The mill, as gear cutting uses it: X (axis 1), and a rotary table as axis 2
// (a whole turn of its motor here is 360°, in 0.1° steps, so an index is
// quick)
struct GearTestModel {
    TestConfigReader config { { { "GearCutting", "true" },
                                { "Axis1Label", "X" },
                                { "Axis2Label", "A" },
                                { "Axis2DisplayUnits", "deg" },
                                { "Axis2ConversionNumerator", "360" },
                                { "Axis2ConversionDivisor", "3600" },
                                { "Axis2StepsPerRev", "3600" },
                                { "Axis2MaxMotorRpm", "50000" } } };
    mgo::MockGpio gpio { false };
    mgo::Model model { gpio, config };
};

} // end anonymous namespace

TEST_CASE("Model:   gear cutting needs the config, and a rotary table as axis 2")
{
    {
        mgo::MockConfigReader config;
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(!model.gearCuttingUnavailable().empty());
        model.changeMode(mgo::Mode::GearCutting);
        REQUIRE(!model
                     .setGearSetup(
                         { .teeth = 20, .cutDistance = -10.0, .depth = 1.0, .depthPerPass = 0.5 })
                     .empty());
        REQUIRE(!model.gearCuttingSet());
    }
    {
        TestConfigReader config { { { "GearCutting", "true" } } };
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(
            model.gearCuttingUnavailable()
            == "Gear cutting needs X to be a rotary table (Axis2DisplayUnits = deg)");
    }
    GearTestModel t;
    t.model.initialise();
    REQUIRE(t.model.gearCuttingUnavailable().empty());
    // (Only in the mode)
    const mgo::GearSetup setup {
        .teeth = 20, .cutDistance = -10.0, .depth = 1.0, .depthPerPass = 0.5
    };
    REQUIRE(!t.model.setGearSetup(setup).empty());
    t.model.changeMode(mgo::Mode::GearCutting);
    REQUIRE(t.model.setGearSetup(setup).empty());
    REQUIRE(t.model.gearCuttingSet());
    // (Leaving the mode clears it)
    t.model.changeMode(mgo::Mode::None);
    REQUIRE(!t.model.gearCuttingSet());
}

TEST_CASE("Model:   gear cutting, every tooth each pass, then A back to where it started")
{
    GearTestModel t;
    mgo::Model& model = t.model;
    model.initialise();
    model.setMotorSpeed(1, 200.0);
    // A starts at 30°, with a memory slot at 30° and one at 100°
    model.setPosition(2, 30.0);
    model.storePosition(2);
    model.selectNextMemorySlot();
    model.storePosition(2, 100.0);
    model.selectPreviousMemorySlot();

    model.changeMode(mgo::Mode::GearCutting);
    // Four teeth; X from 0 by 0.2; the depth 0.2 by 0.1, so two passes
    REQUIRE(model
                .setGearSetup(
                    { .module = 1.0,
                      .teeth = 4,
                      .cutDistance = 0.2,
                      .depth = 0.2,
                      .depthPerPass = 0.1 })
                .empty());
    REQUIRE(model.multiPassAtStart());
    model.multiPassGo();
    REQUIRE(model.getWarning().empty());
    // Paused first, for the depth to be fed in
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Paused);
    REQUIRE(model.multiPass().totalPasses() == 2);
    REQUIRE(model.multiPass().plan().indexStart == Approx(30.0));

    // Watches A between cuts: it only moves while indexing, and each cut is
    // at a whole tooth from the start
    std::set<long> cutAt;
    const auto runPass = [&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        model.multiPassGo();
        while (model.multiPass().inProgress()
               && model.multiPass().state() != mgo::MultiPass::State::Paused) {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            model.checkStatus();
            if (model.multiPass().state() == mgo::MultiPass::State::Cutting) {
                REQUIRE(!model.isMotorRunning(2));
                cutAt.insert(std::lround(model.motorPosition(2)));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };
    runPass();
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Paused);
    REQUIRE(model.multiPass().pass() == 1);
    REQUIRE(cutAt == std::set<long> { 30, 120, 210, 300 });
    REQUIRE(model.motorPosition(2) == Approx(300.0));
    REQUIRE(model.motorPosition(1) == Approx(0.0).margin(0.0001));
    cutAt.clear();
    runPass();
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(model.multiPass().pass() == 2);
    // The second pass went on round (390° is 30° a turn on)
    REQUIRE(cutAt == std::set<long> { 390, 480, 570, 660 });
    // Then A went on round to 750°, two turns from the start, which is shown
    // as where it started, and the memory slots are as they were (the same
    // places on the table)
    REQUIRE(model.motorPosition(2) == Approx(30.0));
    REQUIRE(*model.getMemory(2, 0) == Approx(30.0));
    REQUIRE(*model.getMemory(2, 1) == Approx(100.0));
    // (It's ready to go again)
    REQUIRE(model.multiPassAtStart());
    REQUIRE(runUntilStopped(model));
}

TEST_CASE("Model:   gear cutting's first tooth takes up A's backlash forwards")
{
    GearTestModel t;
    mgo::Model& model = t.model;
    model.initialise();
    model.changeMode(mgo::Mode::GearCutting);
    REQUIRE(
        model.setGearSetup({ .teeth = 4, .cutDistance = 0.2, .depth = 0.1, .depthPerPass = 0.1 })
            .empty());
    model.multiPassGo();
    model.multiPassGo(); // (after feeding in)
    // A backs off, then comes forwards to 0
    double lowest = 0.0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (model.multiPass().state() == mgo::MultiPass::State::Indexing) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        model.checkStatus();
        lowest = std::min(lowest, model.motorPosition(2));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(lowest < -0.5);
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Cutting);
    REQUIRE(model.motorPosition(2) == Approx(0.0).margin(0.001));
    model.stopAllMotors();
    REQUIRE(!model.multiPass().inProgress());
    REQUIRE(runUntilStopped(model));
}

TEST_CASE("Model:   gear cutting stopped between teeth goes on to the next tooth to start again")
{
    // (A slow enough to stop part way: at full speed, 90° takes nearly 2 s)
    TestConfigReader config { { { "GearCutting", "true" },
                                { "Axis2DisplayUnits", "deg" },
                                { "Axis2ConversionNumerator", "360" },
                                { "Axis2ConversionDivisor", "3600" },
                                { "Axis2StepsPerRev", "3600" },
                                { "Axis2MaxMotorRpm", "3000" } } };
    mgo::MockGpio gpio { false };
    mgo::Model model { gpio, config };
    model.initialise();
    model.setMotorSpeed(1, 200.0);
    model.changeMode(mgo::Mode::GearCutting);
    REQUIRE(
        model.setGearSetup({ .teeth = 4, .cutDistance = 0.2, .depth = 0.1, .depthPerPass = 0.1 })
            .empty());
    REQUIRE(model.gearAOnTooth());
    model.multiPassGo();
    model.multiPassGo(); // (after feeding in)
    // Stopped while A turns to the second tooth
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (
        !(model.multiPass().state() == mgo::MultiPass::State::Indexing
          && model.multiPass().startNumber() == 2 && model.motorPosition(2) > 20.0)) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        model.checkStatus();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    model.stopAllMotors();
    REQUIRE(runUntilStopped(model));
    const double stoppedAt = model.motorPosition(2);
    REQUIRE(stoppedAt > 20.0);
    REQUIRE(stoppedAt < 89.0);
    REQUIRE(!model.gearAOnTooth());
    REQUIRE(!model.multiPassAtStart());

    // Enter moves A on to the second tooth (not back), then starts there
    model.multiPassGo();
    REQUIRE(model.multiPassMovingToStart());
    double lowest = stoppedAt;
    const auto deadline2 = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (model.multiPassMovingToStart()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline2);
        model.checkStatus();
        lowest = std::min(lowest, model.motorPosition(2));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(lowest == Approx(stoppedAt));
    REQUIRE(model.motorPosition(2) == Approx(90.0));
    REQUIRE(model.multiPassAtStart());
    model.multiPassGo();
    REQUIRE(model.getWarning().empty());
    REQUIRE(model.multiPass().plan().indexStart == Approx(90.0));

    // Zeroing A puts the first tooth wherever A is again
    model.stopAllMotors();
    REQUIRE(runUntilStopped(model));
    model.goToPosition(2, 100.0);
    REQUIRE(runUntilStopped(model));
    REQUIRE(!model.gearAOnTooth());
    model.zero(2);
    REQUIRE(model.gearAOnTooth());
}

// ---------------------------------------------------------------------------
// Radius cutting
// ---------------------------------------------------------------------------

namespace {

// A 20 mm bar, its end at Z 0, Z negative towards the chuck
mgo::RadiusWork radiusWork(double xMaxSpeed = 0.0)
{
    return { .diameter = 20.0,
             .workEndZ = 0.0,
             .zTowardsChuck = -1.0,
             .xSign = 1.0,
             .clearance = 0.5,
             .xMaxSpeed = xMaxSpeed };
}

// Checks every pass of a plan: it starts off the end face, goes on to it,
// then round an arc about (centreZ, centreX) to the work's diameter, Z only
// ever moving towards the chuck and X outwards. Each pass's arc is the next
// of arcs, and every taper is within the tolerance of it, at its ends and in
// the middle
void checkRadiusPasses(
    const mgo::RadiusPlan& plan,
    double centreZ,
    double centreX,
    const std::vector<double>& arcs)
{
    REQUIRE(plan.error.empty());
    REQUIRE(plan.passes.size() == arcs.size());
    const double tolerance = mgo::RADIUS_CHORD_TOLERANCE + 1e-6;
    for (std::size_t pass = 0; pass < arcs.size(); ++pass) {
        const mgo::MultiPassPath& path = plan.passes[pass];
        const double arc = arcs[pass];
        const auto off
            = [&](double pz, double px) { return std::hypot(px - centreX, pz - centreZ) - arc; };
        REQUIRE(path.points.size() >= 2);
        // On to the end face (or just off it, as the points may be out by up
        // to the tolerance), X staying where it is
        REQUIRE(path.points.front().cut >= 0.0);
        REQUIRE(path.points.front().cut <= tolerance);
        REQUIRE(path.points.front().feed == Approx(path.feedStart));
        REQUIRE(path.points.front().maxCutSpeed == 0.0);
        REQUIRE(std::abs(off(path.points.front().cut, path.feedStart)) <= tolerance);
        double z = path.points.front().cut;
        double x = path.points.front().feed;
        for (std::size_t n = 1; n < path.points.size(); ++n) {
            const mgo::MultiPassPathPoint& p = path.points[n];
            REQUIRE(p.cut < z);
            REQUIRE(p.feed > x);
            REQUIRE(std::abs(off(p.cut, p.feed)) <= tolerance);
            REQUIRE(std::abs(off((z + p.cut) / 2.0, (x + p.feed) / 2.0)) <= tolerance);
            z = p.cut;
            x = p.feed;
        }
        // It ends on the diameter (or just off it)
        REQUIRE(x >= 10.0);
        REQUIRE(x <= 10.0 + tolerance);
    }
}

} // end anonymous namespace

TEST_CASE("Radius: the passes are arcs, from the corner in to the radius")
{
    const mgo::RadiusPlan plan
        = mgo::planRadius({ .radius = 5.0, .depthPerPass = 0.5, .noseRadius = 0.0 }, radiusWork());
    // The corner is 5 x root 2 (7.07) from the centre: 2.07 in 0.5s is five
    // passes, the first taking 0.07 off the corner
    REQUIRE(plan.passes.size() == 5);
    checkRadiusPasses(plan, -5.0, 5.0, { 7.0, 6.5, 6.0, 5.5, 5.0 });
    // Off the end, on the diameter, to the end of the last pass, where it
    // starts (on the end face, the radius in from the diameter)
    REQUIRE(plan.range.cutStart == Approx(0.5));
    REQUIRE(plan.range.feedStart == Approx(10.0));
    REQUIRE(plan.range.cutEnd == Approx(-5.0));
    REQUIRE(plan.range.feedEnd == Approx(5.0));
    // The first passes are short and almost straight; the last goes all the
    // way round, in tapers of a few degrees
    REQUIRE(plan.passes.front().points.size() < plan.passes.back().points.size());
    REQUIRE(plan.passes.back().points.size() > 10);

    // A full ball end: the last pass starts on the centre line
    const mgo::RadiusPlan ball
        = mgo::planRadius({ .radius = 10.0, .depthPerPass = 0.5 }, radiusWork());
    // (14.14 from the corner: 4.14 in 0.5s is nine passes)
    checkRadiusPasses(ball, -10.0, 0.0, { 14.0, 13.5, 13.0, 12.5, 12.0, 11.5, 11.0, 10.5, 10.0 });
    REQUIRE(ball.passes.back().feedStart == Approx(0.0).margin(mgo::RADIUS_CHORD_TOLERANCE));
    REQUIRE(ball.range.cutEnd == Approx(-10.0));
}

TEST_CASE("Radius: a nose radius moves the path")
{
    // The tip, as touched off, follows an arc the same size as the cut's plus
    // the nose radius, its centre moved towards the chuck and the centre line
    // by the nose radius
    const mgo::RadiusPlan plan
        = mgo::planRadius({ .radius = 5.0, .depthPerPass = 0.5, .noseRadius = 0.4 }, radiusWork());
    checkRadiusPasses(plan, -5.4, 4.6, { 7.4, 6.9, 6.4, 5.9, 5.4 });
    REQUIRE(plan.range.cutEnd == Approx(-5.4));
    REQUIRE(plan.range.feedEnd == Approx(4.6));
}

TEST_CASE("Radius: Z slows where X couldn't keep up")
{
    const double xMax = 100.0;
    const mgo::RadiusPlan plan
        = mgo::planRadius({ .radius = 5.0, .depthPerPass = 0.5 }, radiusWork(xMax));
    REQUIRE(plan.error.empty());
    const mgo::MultiPassPath& last = plan.passes.back();
    double slowest = 1e9;
    for (std::size_t n = 1; n < last.points.size(); ++n) {
        const auto& from = last.points[n - 1];
        const auto& to = last.points[n];
        REQUIRE(to.maxCutSpeed > 0.0);
        // X's speed at Z's limit
        const double xSpeed
            = to.maxCutSpeed * std::abs(to.feed - from.feed) / std::abs(to.cut - from.cut);
        REQUIRE(xSpeed == Approx(mgo::RADIUS_X_SPEED_FRACTION * xMax));
        slowest = std::min(slowest, to.maxCutSpeed);
    }
    // Slowest at the end face, where the arc is nearly square to Z
    REQUIRE(slowest == last.points[1].maxCutSpeed);
    REQUIRE(slowest < 10.0);
}

TEST_CASE("Radius: what can't be cut")
{
    const auto error = [](const mgo::RadiusSetup& setup, mgo::RadiusWork work = radiusWork()) {
        return mgo::planRadius(setup, work).error;
    };
    REQUIRE(error({ .radius = 5.0, .depthPerPass = 0.5 }).empty());
    REQUIRE(!error({ .radius = 0.0, .depthPerPass = 0.5 }).empty());
    REQUIRE(
        error({ .radius = 10.1, .depthPerPass = 0.5 })
        == "The radius can't be more than half the diameter (10.000 is a full ball end)");
    REQUIRE(!error({ .radius = 5.0, .depthPerPass = 0.0 }).empty());
    REQUIRE(!error({ .radius = 5.0, .depthPerPass = 0.5, .noseRadius = -0.1 }).empty());
    REQUIRE(!error({ .radius = 5.0, .depthPerPass = 0.001 }).empty());
    auto noWork = radiusWork();
    noWork.diameter = 0.0;
    REQUIRE(
        error({ .radius = 5.0, .depthPerPass = 0.5 }, noWork) == "The work's diameter isn't set");
}

namespace {

// A shoulder 20 mm from the end of a 20 mm bar, down to 12 mm, with a 2 mm
// fillet: the fillet's top is 8 from the centre line, and it starts 18 from
// the end
mgo::RadiusSetup shoulderSetup(double noseRadius = 0.0)
{
    return { .kind = mgo::RadiusKind::Shoulder,
             .radius = 2.0,
             .depthPerPass = 0.5,
             .noseRadius = noseRadius,
             .finishedDiameter = 12.0,
             .shoulderLength = 20.0 };
}

} // end anonymous namespace

TEST_CASE("Radius: a shoulder is turned with straight passes, then the fillet in arcs")
{
    const mgo::RadiusPlan plan = mgo::planRadius(shoulderSetup(), radiusWork());
    REQUIRE(plan.error.empty());
    // Four passes down to the fillet's top (10 to 8), four down to the
    // finished diameter (8 to 6), then four arcs (0.5 to 2)
    REQUIRE(plan.passes.size() == 12);
    REQUIRE(
        plan.arcs
        == std::vector<double> { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.5, 1.0, 1.5, 2.0 });
    REQUIRE(plan.range.cutStart == Approx(0.5));
    REQUIRE(plan.range.cutEnd == Approx(-20.0));
    REQUIRE(plan.range.feedStart == Approx(10.0));
    REQUIRE(plan.range.feedEnd == Approx(6.0));
    // The straight passes, from off the end: to the shoulder, then to where
    // the fillet starts
    for (std::size_t n = 0; n < 8; ++n) {
        const mgo::MultiPassPath& path = plan.passes[n];
        REQUIRE(!path.cutStart.has_value());
        REQUIRE(path.feedStart == Approx(n < 4 ? 9.5 - 0.5 * n : 7.5 - 0.5 * (n - 4)));
        REQUIRE(path.points.size() == 1);
        REQUIRE(path.points[0].cut == Approx(n < 4 ? -20.0 : -18.0));
        REQUIRE(path.points[0].feed == Approx(path.feedStart));
    }
    // Each arc starts just short of the block in the corner, goes on to its
    // side, then round about its corner (Z -18, X 8) to its top, Z only ever
    // moving towards the chuck and X outwards, every taper within the
    // tolerance of the arc
    const double tolerance = mgo::RADIUS_CHORD_TOLERANCE + 1e-6;
    for (std::size_t n = 8; n < 12; ++n) {
        const mgo::MultiPassPath& path = plan.passes[n];
        const double arc = plan.arcs[n];
        const auto off = [&](double z, double x) { return std::hypot(z + 18.0, x - 8.0) - arc; };
        REQUIRE(path.cutStart.has_value());
        REQUIRE(*path.cutStart == Approx(-17.5));
        REQUIRE(path.feedStart == Approx(8.0 - arc).margin(tolerance));
        REQUIRE(path.points.front().cut == Approx(-18.0).margin(tolerance));
        REQUIRE(path.points.front().feed == Approx(path.feedStart));
        double z = path.points.front().cut;
        double x = path.points.front().feed;
        for (std::size_t p = 1; p < path.points.size(); ++p) {
            const mgo::MultiPassPathPoint& point = path.points[p];
            REQUIRE(point.cut < z);
            REQUIRE(point.feed > x);
            REQUIRE(std::abs(off(point.cut, point.feed)) <= tolerance);
            REQUIRE(std::abs(off((z + point.cut) / 2.0, (x + point.feed) / 2.0)) <= tolerance);
            z = point.cut;
            x = point.feed;
        }
        // It ends on the block's top (with a sharp tool, nothing's left above)
        REQUIRE(z == Approx(-18.0 - arc).margin(tolerance));
        REQUIRE(x == Approx(8.0).margin(tolerance));
    }
}

TEST_CASE("Radius: a shoulder's nose radius")
{
    // The tip follows an arc the nose radius smaller than the cut, its
    // centre moved towards the chuck and the centre line by the nose radius.
    // The 0.5 mm arc is still cut (0.1 for the tip)
    const mgo::RadiusPlan plan = mgo::planRadius(shoulderSetup(0.4), radiusWork());
    REQUIRE(plan.error.empty());
    REQUIRE(plan.passes.size() == 12);
    const double tolerance = mgo::RADIUS_CHORD_TOLERANCE + 1e-6;
    for (std::size_t n = 8; n < 12; ++n) {
        const mgo::MultiPassPath& path = plan.passes[n];
        const double tipArc = plan.arcs[n] - 0.4;
        // On to the arc's start, the nose radius past the block's side
        REQUIRE(path.points.front().cut == Approx(-18.4).margin(tolerance));
        const std::size_t arcEnd = n == 11 ? path.points.size() - 1 : path.points.size();
        for (std::size_t p = 0; p < arcEnd; ++p) {
            const mgo::MultiPassPathPoint& point = path.points[p];
            REQUIRE(std::abs(std::hypot(point.cut + 18.4, point.feed - 7.6) - tipArc) <= tolerance);
        }
    }
    // The last pass ends by going up the shoulder's face, X alone, to the
    // fillet's top: the arc ends the nose radius below it
    const mgo::MultiPassPath& last = plan.passes.back();
    const mgo::MultiPassPathPoint& up = last.points.back();
    const mgo::MultiPassPathPoint& before = last.points[last.points.size() - 2];
    REQUIRE(before.cut == Approx(-20.0).margin(tolerance));
    REQUIRE(before.feed == Approx(7.6).margin(tolerance));
    REQUIRE(up.cut == before.cut);
    REQUIRE(up.feed == Approx(8.0));
    // (Only on the last pass)
    REQUIRE(plan.passes[10].points.back().feed == Approx(7.6).margin(tolerance));

    // A nose as big as the fillet: arcs it would fill aren't cut, and the
    // last is just on to the corner and up the face
    const mgo::RadiusPlan full = mgo::planRadius(shoulderSetup(2.0), radiusWork());
    REQUIRE(full.error.empty());
    REQUIRE(full.passes.size() == 9);
    const mgo::MultiPassPath& corner = full.passes.back();
    REQUIRE(corner.feedStart == Approx(6.0));
    REQUIRE(corner.points.size() == 2);
    REQUIRE(corner.points[0].cut == Approx(-20.0));
    REQUIRE(corner.points[0].feed == Approx(6.0));
    REQUIRE(corner.points[1].cut == Approx(-20.0));
    REQUIRE(corner.points[1].feed == Approx(8.0));
}

TEST_CASE("Radius: a fillet that starts at the end face, or fills the step")
{
    // The fillet as long as the shoulder is from the end: no passes down to
    // the finished diameter, as there's nothing in front of the fillet
    auto setup = shoulderSetup();
    setup.shoulderLength = 2.0;
    mgo::RadiusPlan plan = mgo::planRadius(setup, radiusWork());
    REQUIRE(plan.error.empty());
    REQUIRE(plan.passes.size() == 8);
    REQUIRE(*plan.passes[4].cutStart == Approx(0.5));
    // The fillet as big as the step: no passes down to its top
    setup = shoulderSetup();
    setup.radius = 4.0;
    plan = mgo::planRadius(setup, radiusWork());
    REQUIRE(plan.error.empty());
    REQUIRE(plan.passes.size() == 16);
    REQUIRE(plan.passes.front().points[0].cut == Approx(-16.0));
}

TEST_CASE("Radius: shoulders that can't be cut")
{
    const auto error
        = [](const mgo::RadiusSetup& setup) { return mgo::planRadius(setup, radiusWork()).error; };
    REQUIRE(error(shoulderSetup()).empty());
    auto setup = shoulderSetup();
    setup.finishedDiameter = 0.0;
    REQUIRE(error(setup) == "Type the finished diameter");
    setup = shoulderSetup();
    setup.finishedDiameter = 20.0;
    REQUIRE(error(setup) == "The finished diameter must be less than the work's (20.000)");
    setup = shoulderSetup();
    setup.shoulderLength = 0.0;
    REQUIRE(error(setup) == "Type the length to the shoulder");
    setup = shoulderSetup();
    setup.radius = 4.1;
    REQUIRE(error(setup) == "The radius can't be more than the step's height (4.000)");
    setup = shoulderSetup();
    setup.shoulderLength = 1.9;
    REQUIRE(error(setup) == "The radius can't be more than the length to the shoulder");
    setup = shoulderSetup();
    setup.noseRadius = 2.1;
    REQUIRE(error(setup) == "The tool's nose radius can't be more than the fillet's radius");
    setup = shoulderSetup();
    setup.depthPerPass = 0.0;
    REQUIRE(error(setup) == "Type the depth per pass");
    setup = shoulderSetup();
    setup.depthPerPass = 0.01;
    REQUIRE(error(setup).ends_with("passes: make the depth per pass larger"));
}

namespace {

// Two passes, each along a path of two points
mgo::MultiPassPlan pathPlan()
{
    mgo::MultiPassPlan plan;
    plan.cutStart = 0.0;
    plan.cutEnd = -3.0;
    plan.feedStart = 5.0;
    plan.feedEnd = 4.0;
    plan.paths = { { .feedStart = 4.5,
                     .points = { { .cut = -1.0, .feed = 4.5 },
                                 { .cut = -2.0, .feed = 5.0, .maxCutSpeed = 10.0 } } },
                   { .feedStart = 4.0,
                     .points = { { .cut = -1.0, .feed = 4.0 }, { .cut = -3.0, .feed = 5.0 } } } };
    return plan;
}

} // end anonymous namespace

TEST_CASE("MultiPass: following paths")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    REQUIRE(mp.start(pathPlan()).empty());
    REQUIRE(mp.followsPaths());
    REQUIRE(mp.totalPasses() == 2);
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    REQUIRE(mp.pass() == 2);
    // To each path's start, then along it, the feed axis following from point
    // to point (more slowly where a point says so), then straight back
    REQUIRE(
        machine.log
        == Log { "feed 4.5",
                 "cut -1 at 40",
                 "cut -2 at 10 following -0.5",
                 "cut 0 at 1000",
                 "feed 4",
                 "cut -1 at 40",
                 "cut -3 at 40 following -0.5",
                 "cut 0 at 1000" });
    REQUIRE(machine.cutSpeed() == Approx(40.0));
    REQUIRE(machine.feedPosition() == Approx(5.0));
}

TEST_CASE("MultiPass: a path with its own start, and a point moving the feed axis alone")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = pathPlan();
    // The first pass starts nearer the work, and ends up a face
    plan.paths[0] = { .feedStart = 4.5,
                      .points = { { .cut = -1.0, .feed = 4.5 }, { .cut = -1.0, .feed = 5.0 } },
                      .cutStart = -0.5 };
    REQUIRE(mp.start(plan).empty());
    machine.run(mp);
    REQUIRE(mp.state() == mgo::MultiPass::State::Finished);
    // The feed axis to the path's start, then the cut axis there at full
    // speed, then along the path, then back to the path's start. The next
    // pass starts at the plan's start
    REQUIRE(
        machine.log
        == Log { "feed 4.5",
                 "cut -0.5 at 1000",
                 "cut -1 at 40",
                 "feed 5",
                 "cut -0.5 at 1000",
                 "feed 4",
                 "cut 0 at 1000",
                 "cut -1 at 40",
                 "cut -3 at 40 following -0.5",
                 "cut 0 at 1000" });
    REQUIRE(machine.cutSpeed() == Approx(40.0));
}

TEST_CASE("MultiPass: a speed set while following a path is used from then on")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    REQUIRE(mp.start(pathPlan()).empty());
    for (int n = 0; n < 2; ++n) {
        machine.finishMoves();
        mp.update();
    }
    REQUIRE(machine.log.at(2) == "cut -2 at 10 following -0.5");
    // (Set during the slowed move: it's the cut speed now, slowed or not)
    machine.setCutSpeed(15.0);
    machine.run(mp);
    REQUIRE(machine.log.at(5) == "cut -1 at 15");
    REQUIRE(machine.log.at(6) == "cut -3 at 15 following -0.5");
    REQUIRE(machine.cutSpeed() == Approx(15.0));
}

TEST_CASE("MultiPass: paths it won't follow")
{
    FakeMultiPassMachine machine;
    mgo::MultiPass mp(machine);
    auto plan = pathPlan();
    plan.paths[1].points[1].cut = -0.5; // (back towards the start)
    REQUIRE(mp.start(plan) == "A path's cut axis can't move back towards its start");
    plan = pathPlan();
    plan.paths[1].points[1] = plan.paths[1].points[0]; // (going nowhere)
    REQUIRE(mp.start(plan) == "Each point of a path must move an axis");
    plan = pathPlan();
    plan.paths[1].cutStart = -1.0; // (its first point is there already, X too)
    REQUIRE(mp.start(plan) == "Each point of a path must move an axis");
    plan = pathPlan();
    plan.paths[0].points.clear();
    REQUIRE(mp.start(plan) == "A path has no points");
    plan = pathPlan();
    plan.feedCorrection = 0.01;
    REQUIRE(!mp.start(plan).empty());
    plan = pathPlan();
    plan.feedManual = true;
    REQUIRE(!mp.start(plan).empty());
    REQUIRE(!mp.inProgress());
}

TEST_CASE("Model:   radius cutting needs the current feature")
{
    {
        mgo::MockConfigReader config;
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(!model.radiusUnavailable().empty());
    }
    auto config = featureConfig();
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    REQUIRE(!model.radiusUnavailable().empty());
    model.setPosition(2, 5.0);
    model.diameterIsSet();
    REQUIRE(!model.radiusUnavailable().empty());
    model.markWorkEnd();
    REQUIRE(model.radiusUnavailable().empty());
    // (Only in the mode)
    const mgo::RadiusSetup setup { .radius = 2.0, .depthPerPass = 0.3 };
    REQUIRE(!model.setRadiusSetup(setup).empty());
    model.changeMode(mgo::Mode::Radius);
    REQUIRE(model.setRadiusSetup(setup).empty());
    REQUIRE(model.radiusSet());
    model.changeMode(mgo::Mode::None);
    REQUIRE(!model.radiusSet());
    // Not on the inside of the work
    model.setRetractionDirection(mgo::XDirection::Inwards);
    REQUIRE(!model.radiusUnavailable().empty());
}

TEST_CASE("Model:   radius cutting, every pass round an arc")
{
    auto config = featureConfig();
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    // (As the controller starts with)
    model.setMotorSpeed(1, 40.0);
    model.setMotorSpeed(2, 20.0);
    // A 10 mm bar, its end at Z 0 (Z negative towards the chuck)
    model.setPosition(2, 5.0);
    model.diameterIsSet();
    model.markWorkEnd();
    model.changeMode(mgo::Mode::Radius);
    // A 2 mm radius: the corner is 0.83 out, so three passes of 0.3. With a
    // 0.4 mm nose radius
    REQUIRE(
        model.setRadiusSetup({ .radius = 2.0, .depthPerPass = 0.3, .noseRadius = 0.4 }).empty());
    REQUIRE(model.getMultiPassRange().cutStart == Approx(0.5));
    REQUIRE(model.getMultiPassRange().feedStart == Approx(5.0));

    model.multiPassGo(); // (to the start)
    REQUIRE(runUntilAtStart(model));
    REQUIRE(model.multiPassAtStart());
    model.multiPassGo();
    REQUIRE(model.getWarning().empty());
    REQUIRE(model.multiPass().inProgress());
    REQUIRE(model.multiPass().totalPasses() == 3);

    // While cutting, Z only moves towards the chuck, X only outwards, and
    // (on the last pass) the tip stays on its arc: the radius plus the nose
    // radius, about Z -2.4, X 2.6 (see planRadius())
    double furthestOff = 0.0;
    double lastZ = 1.0;
    double lastX = 0.0;
    int lastPass = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (model.multiPass().inProgress()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        model.checkStatus();
        const double z = model.motorPosition(1);
        const double x = model.motorPosition(2);
        if (model.multiPass().state() == mgo::MultiPass::State::Cutting) {
            if (model.multiPass().pass() != lastPass) {
                lastPass = model.multiPass().pass();
                lastZ = z;
                lastX = x;
            }
            REQUIRE(z <= lastZ + 0.0001);
            // (Less a step, as X may correct a part-step of rounding as Z
            // moves on to the end face)
            REQUIRE(x >= lastX - 0.0011);
            lastZ = z;
            lastX = x;
            if (lastPass == 3 && z < -0.0001) {
                furthestOff = std::max(furthestOff, std::abs(std::hypot(z + 2.4, x - 2.6) - 2.4));
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    INFO(model.multiPass().message());
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(model.getWarning().empty());
    // (X follows Z in small updates, so lags it a little)
    REQUIRE(furthestOff < 0.02);
    // Back off the end, on the diameter (or just off it: see planRadius()),
    // which is unchanged
    REQUIRE(model.motorPosition(1) == Approx(0.5).margin(0.0001));
    REQUIRE(model.motorPosition(2) >= 5.0 - 0.0001);
    REQUIRE(model.motorPosition(2) <= 5.0 + mgo::RADIUS_CHORD_TOLERANCE + 0.0011);
    REQUIRE(model.getFeatureDiameterMm() == Approx(10.0));
    REQUIRE(model.motorSpeed(1) == Approx(40.0));
}

TEST_CASE("Model:   radius cutting, a shoulder with a fillet")
{
    auto config = featureConfig();
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    model.setMotorSpeed(1, 40.0);
    model.setMotorSpeed(2, 20.0);
    // A 10 mm bar, its end at Z 0 (Z negative towards the chuck)
    model.setPosition(2, 5.0);
    model.diameterIsSet();
    model.markWorkEnd();
    model.changeMode(mgo::Mode::Radius);
    // Down to 8 mm, 3 mm from the end, with a 0.5 mm fillet (its top at 4.5
    // from the centre line, starting 2.5 from the end): two passes to the
    // fillet's top, two to the finished diameter, then arcs of 0.2 and 0.5,
    // with a 0.1 mm nose radius
    REQUIRE(model
                .setRadiusSetup(
                    { .kind = mgo::RadiusKind::Shoulder,
                      .radius = 0.5,
                      .depthPerPass = 0.3,
                      .noseRadius = 0.1,
                      .finishedDiameter = 8.0,
                      .shoulderLength = 3.0 })
                .empty());
    REQUIRE(model.radiusPassArcs() == std::vector<double> { 0.0, 0.0, 0.0, 0.0, 0.2, 0.5 });

    model.multiPassGo(); // (to the start)
    REQUIRE(runUntilAtStart(model));
    model.multiPassGo();
    REQUIRE(model.getWarning().empty());
    REQUIRE(model.multiPass().totalPasses() == 6);

    // While cutting, Z never goes further than the shoulder, nor X below the
    // finished diameter; on the arcs, never nearer the chuck than the
    // fillet's start, and the tip stays on its arc (the fillet less the nose
    // radius, about Z -2.6, X 4.4: see planRadius())
    double furthestOff = 0.0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (model.multiPass().inProgress()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        model.checkStatus();
        const double z = model.motorPosition(1);
        const double x = model.motorPosition(2);
        REQUIRE(z >= -3.0 - mgo::RADIUS_CHORD_TOLERANCE - 0.0011);
        REQUIRE(x >= 4.0 - 0.0011);
        const int pass = model.multiPass().pass();
        if (pass == 6 && model.multiPass().state() == mgo::MultiPass::State::Cutting && z < -2.6
            && x < 4.4) {
            furthestOff = std::max(furthestOff, std::abs(std::hypot(z + 2.6, x - 4.4) - 0.4));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    INFO(model.multiPass().message());
    REQUIRE(model.multiPass().state() == mgo::MultiPass::State::Finished);
    REQUIRE(model.getWarning().empty());
    REQUIRE(furthestOff < 0.02);
    // The last pass went up the shoulder's face to the fillet's top, then
    // back to just short of the fillet
    REQUIRE(model.motorPosition(1) == Approx(-2.0).margin(0.0001));
    REQUIRE(model.motorPosition(2) == Approx(4.5).margin(0.0011));
    // The step is turned from the end: that's the feature's diameter now
    REQUIRE(model.getFeatureDiameterMm() == Approx(8.0));
    REQUIRE(model.motorSpeed(1) == Approx(40.0));
}

// The tool library (see toollibrary.h)

namespace {

// A file in the temporary directory, removed (with its backup) afterwards
struct TemporaryToolFile {
    std::string path;
    explicit TemporaryToolFile(const std::string& name)
        : path((std::filesystem::temp_directory_path() / ("lc_test_" + name + ".cfg")).string())
    {
        remove();
    }
    ~TemporaryToolFile()
    {
        remove();
    }
    void remove() const
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        std::filesystem::remove(path + ".bak", ec);
        std::filesystem::remove(path + ".new", ec);
    }
};

} // end anonymous namespace

TEST_CASE("Tools:   a new library has only the reference tool, which is current")
{
    mgo::ToolLibrary library;
    REQUIRE(library.tools().size() == 1);
    REQUIRE(library.current().number == 1);
    REQUIRE(library.current().axis1OffsetMm == 0.0);
    REQUIRE(library.nextFreeNumber() == 2);
    REQUIRE(!library.setCurrent(2));
    library.store({ .number = 3, .description = "Parting tool" });
    library.store({ .number = 2, .description = "Left-hand turning tool" });
    REQUIRE(library.tools().size() == 3);
    // (In number order)
    REQUIRE(library.tools().at(1).number == 2);
    REQUIRE(library.nextFreeNumber() == 4);
    REQUIRE(library.setCurrent(3));
    REQUIRE(library.current().description == "Parting tool");
    // Storing a tool again replaces it
    library.store({ .number = 3, .description = "Parting tool, 2 mm" });
    REQUIRE(library.tools().size() == 3);
    REQUIRE(library.find(3)->description == "Parting tool, 2 mm");
}

TEST_CASE("Tools:   offsets measured from touches")
{
    // Tool 1 touched the end at Z 0 and the diameter at X 10. With the same
    // positions, the new tool touched them at Z 1.5 and X 9.6: its tip is
    // 1.5 lower than tool 1's in Z, and 0.4 higher in X
    const mgo::Tool reference { .number = 1 };
    const auto [z, x] = mgo::ToolLibrary::measuredOffsets(
        reference, { .axis1Mm = 0.0, .axis2Mm = 10.0 }, { .axis1Mm = 1.5, .axis2Mm = 9.6 });
    REQUIRE(z == Approx(-1.5));
    REQUIRE(x == Approx(0.4));
    // Measured from another tool, its offsets are added
    const mgo::Tool other { .number = 2, .axis1OffsetMm = 2.0, .axis2OffsetMm = -1.0 };
    const auto [z2, x2] = mgo::ToolLibrary::measuredOffsets(
        other, { .axis1Mm = 0.0, .axis2Mm = 10.0 }, { .axis1Mm = 1.5, .axis2Mm = 9.6 });
    REQUIRE(z2 == Approx(0.5));
    REQUIRE(x2 == Approx(-0.6));
}

TEST_CASE("Tools:   measuring the reference tool again moves every tool's offsets")
{
    mgo::ToolLibrary library;
    library.store({ .number = 2, .axis1OffsetMm = 1.0, .axis2OffsetMm = 2.0 });
    library.store({ .number = 3, .axis1OffsetMm = -1.0, .axis2OffsetMm = 0.5 });
    // The reference tool's tip is now 0.1 further in Z (e.g. a new insert)
    library.store({ .number = 1, .description = "New insert", .axis1OffsetMm = 0.1 });
    REQUIRE(library.find(1)->axis1OffsetMm == 0.0);
    REQUIRE(library.find(1)->axis2OffsetMm == 0.0);
    REQUIRE(library.find(1)->description == "New insert");
    REQUIRE(library.find(2)->axis1OffsetMm == Approx(0.9));
    REQUIRE(library.find(2)->axis2OffsetMm == Approx(2.0));
    REQUIRE(library.find(3)->axis1OffsetMm == Approx(-1.1));
}

TEST_CASE("Tools:   the library's file, written and read back")
{
    mgo::ToolLibrary library;
    library.store({ .number = 1, .description = "Right-hand turning tool", .noseRadiusMm = 0.4 });
    library.store(
        { .number = 2,
          .description = "Threading | 60 deg",
          .noseRadiusMm = 0.0,
          .axis1OffsetMm = -1.2345,
          .axis2OffsetMm = 0.5678,
          .measured = "2026-11-16" });
    REQUIRE(library.setCurrent(2));
    const std::string text = library.toText();
    std::vector<std::string> errors;
    const auto read = mgo::ToolLibrary::fromText(text, errors);
    REQUIRE(errors.empty());
    REQUIRE(read.tools().size() == 2);
    REQUIRE(read.current().number == 2);
    const mgo::Tool* two = read.find(2);
    REQUIRE(two);
    // (A | in the description is kept: it's the last field)
    REQUIRE(two->description == "Threading | 60 deg");
    REQUIRE(two->axis1OffsetMm == Approx(-1.2345));
    REQUIRE(two->axis2OffsetMm == Approx(0.5678));
    REQUIRE(two->measured == "2026-11-16");
    REQUIRE(read.find(1)->noseRadiusMm == Approx(0.4));
    REQUIRE(read.find(1)->description == "Right-hand turning tool");
}

TEST_CASE("Tools:   lines of the file which can't be read are left out, with errors")
{
    std::vector<std::string> errors;
    const auto library = mgo::ToolLibrary::fromText(
        "# A comment\n"
        "Current = 7\n"
        "1 | 0.5 | 0 | 0.4 |  | Reference\n"
        "2 | -1 | 0.5 | 0.2 | 2026-11-16 | Good\n"
        "2 | -1 | 0.5 | 0.2 | 2026-11-16 | Twice\n"
        "3 | x | 0.5 | 0.2 | | Not a number\n"
        "100 | 0 | 0 | 0 | | Too high\n"
        "4 | 0 | 0 | 0\n",
        errors);
    // The reference tool's offsets are ignored; tools 2 (once) and 1 are kept
    REQUIRE(library.tools().size() == 2);
    REQUIRE(library.find(1)->axis1OffsetMm == 0.0);
    REQUIRE(library.find(2)->description == "Good");
    // Tool 7 isn't there, so tool 1 stays current
    REQUIRE(library.current().number == 1);
    REQUIRE(errors.size() == 6);
    REQUIRE(errors.at(0).starts_with("Line 3:"));
}

TEST_CASE("Tools:   saving the library keeps the file it replaces")
{
    TemporaryToolFile file("tools_save");
    std::vector<std::string> errors;
    // (No file yet: not an error)
    auto library = mgo::readToolLibrary(file.path, errors);
    REQUIRE(errors.empty());
    REQUIRE(library.tools().size() == 1);
    library.store({ .number = 2, .description = "First" });
    REQUIRE(mgo::writeToolLibrary(library, file.path).empty());
    REQUIRE(!std::filesystem::exists(file.path + ".bak"));
    library.store({ .number = 2, .description = "Second" });
    REQUIRE(mgo::writeToolLibrary(library, file.path).empty());
    REQUIRE(mgo::readToolLibrary(file.path, errors).find(2)->description == "Second");
    REQUIRE(mgo::readToolLibrary(file.path + ".bak", errors).find(2)->description == "First");
    REQUIRE(errors.empty());
}

namespace {

// A model with the tool library (and the current feature), its file in the
// temporary directory: the work's end at Z 0, 20 diameter (X 10), with
// tool 1
struct ToolModel {
    TemporaryToolFile file;
    TestConfigReader config;
    mgo::MockGpio gpio { false };
    mgo::Model model { gpio, config };
    explicit ToolModel(const std::string& name)
        : file(name)
        , config(
              { { "ToolLibrary", "true" },
                { "ToolLibraryFile", file.path },
                { "CurrentFeature", "true" } })
    {
        model.initialise();
        model.setMotorSpeed(1, 200.0);
        model.setMotorSpeed(2, 200.0);
        model.setPosition(2, 10.0);
        model.diameterIsSet();
        model.markWorkEnd();
    }
    void moveTo(double z, double x)
    {
        model.goToPosition(1, z);
        model.goToPosition(2, x);
        REQUIRE(runUntilStopped(model));
    }
    // Touches the diameter at X x, coming in (X goes down into the work)
    // from 0.2 out; then the end at Z z, coming in (Z goes down towards the
    // chuck) from 0.2 off it, with X 1 deeper than the diameter
    void touch(double z, double x)
    {
        moveTo(z + 0.2, x + 0.2);
        moveTo(z + 0.2, x);
        REQUIRE(model.recordToolTouch());
        moveTo(z + 0.2, x - 1.0);
        moveTo(z, x - 1.0);
        REQUIRE(model.recordToolTouch());
    }
};

} // end anonymous namespace

TEST_CASE("Model:   changing tool shifts the positions, keeping memories and the feature")
{
    ToolModel t("tools_change");
    // (No file yet: tool 1 only)
    REQUIRE(t.model.toolLibrary().tools().size() == 1);
    REQUIRE(t.model.toolChangeUnavailable().empty());
    t.model.storePosition(1);
    t.model.storePosition(2);

    // Tool 2's tip is 1.5 further towards the chuck than tool 1's, and 0.4
    // further in (towards the centre), so it touches with Z 1.5 further from
    // the chuck and X 0.4 further out. (Both axes' positions go down towards
    // the chuck and the centre)
    REQUIRE(t.model.startToolMeasurement(2).empty());
    t.touch(0.0, 10.0);
    t.touch(1.5, 10.4);
    REQUIRE(t.model.toolTouchStep() == mgo::ToolTouchStep::Finished);
    const auto offsets = t.model.toolMeasurementOffsets();
    REQUIRE(offsets);
    REQUIRE(offsets->axis1Mm == Approx(-1.5).margin(0.0011));
    REQUIRE(offsets->axis2Mm == Approx(-0.4).margin(0.0011));
    REQUIRE(t.model.finishToolMeasurement("Left-hand turning tool", 0.2).empty());
    REQUIRE(!t.model.isMeasuringTool());
    REQUIRE(t.model.toolLibrary().current().number == 2);

    // Tool 2 is at the end (Z 1.5 with tool 1's positions): it now reads 0,
    // the work's end, as tool 1 did there
    REQUIRE(t.model.motorPosition(1) == Approx(0.0).margin(0.0011));
    REQUIRE(t.model.motorPosition(2) == Approx(9.0).margin(0.0011));
    // The memory slot and the feature are where they were on the work
    REQUIRE(t.model.getMemory(1, 0) == Approx(0.0));
    REQUIRE(t.model.getMemory(2, 0) == Approx(10.0));
    REQUIRE(t.model.getFeatureDiameterMm() == Approx(20.0));
    REQUIRE(t.model.getWorkEndZ() == Approx(0.0));
    // X is still measured from the centre
    REQUIRE(t.model.getDiameterMm() == Approx(18.0).margin(0.0021));

    // Back to tool 1: back to the same steps
    const long z2 = t.model.motorStep(1);
    const long x2 = t.model.motorStep(2);
    REQUIRE(t.model.selectTool(1).empty());
    REQUIRE(t.model.motorPosition(1) == Approx(1.5).margin(0.0011));
    REQUIRE(t.model.selectTool(2).empty());
    REQUIRE(t.model.motorStep(1) == z2);
    REQUIRE(t.model.motorStep(2) == x2);

    // The library was saved, with tool 2 current
    std::vector<std::string> errors;
    const auto saved = mgo::readToolLibrary(t.file.path, errors);
    REQUIRE(errors.empty());
    REQUIRE(saved.current().number == 2);
    REQUIRE(saved.find(2)->description == "Left-hand turning tool");
    REQUIRE(saved.find(2)->noseRadiusMm == Approx(0.2));
    REQUIRE(saved.find(2)->axis1OffsetMm == Approx(-1.5).margin(0.0011));
    REQUIRE(!saved.find(2)->measured.empty());
}

TEST_CASE("Model:   a touch is refused unless the axis came in towards the surface")
{
    ToolModel t("tools_direction");
    REQUIRE(t.model.startToolMeasurement(2).empty());
    // X moved out on to the diameter: refused, as its backlash would be
    // taken up the other way
    t.moveTo(0.2, 9.8);
    t.moveTo(0.2, 10.0);
    REQUIRE(!t.model.recordToolTouch());
    REQUIRE(!t.model.getWarning().empty());
    REQUIRE(t.model.toolTouchStep() == mgo::ToolTouchStep::ReferenceDiameter);
    t.moveTo(0.2, 10.2);
    t.moveTo(0.2, 10.0);
    REQUIRE(t.model.recordToolTouch());
    REQUIRE(t.model.getWarning().empty());
    // Z moved away from the chuck on to the end: refused
    t.moveTo(-0.2, 9.0);
    t.moveTo(0.0, 9.0);
    REQUIRE(!t.model.recordToolTouch());
    REQUIRE(t.model.toolTouchStep() == mgo::ToolTouchStep::ReferenceEnd);
    t.model.cancelToolMeasurement();
    REQUIRE(!t.model.isMeasuringTool());
    REQUIRE(t.model.toolLibrary().tools().size() == 1);
}

TEST_CASE("Model:   when a tool can't be changed or measured")
{
    ToolModel t("tools_unavailable");
    // Not the tool in use (the others are measured from it)
    REQUIRE(!t.model.toolMeasurementUnavailable(1).empty());
    REQUIRE(t.model.toolMeasurementUnavailable(2).empty());
    // Not with a boring retraction: external tools only
    t.model.setRetractionDirection(mgo::XDirection::Inwards);
    REQUIRE(!t.model.toolMeasurementUnavailable(2).empty());
    t.model.setRetractionDirection(mgo::XDirection::Outwards);
    // Not while threading
    t.model.changeMode(mgo::Mode::Threading);
    REQUIRE(!t.model.toolChangeUnavailable().empty());
    REQUIRE(!t.model.selectTool(1).empty());
    t.model.changeMode(mgo::Mode::None);
    // Not while measuring; and entering a mode cancels measuring
    REQUIRE(t.model.startToolMeasurement(2).empty());
    REQUIRE(!t.model.toolChangeUnavailable().empty());
    t.model.changeMode(mgo::Mode::Taper);
    REQUIRE(!t.model.isMeasuringTool());
    t.model.changeMode(mgo::Mode::None);
    // Not without the tool library
    TestConfigReader config({});
    mgo::MockGpio gpio(false);
    mgo::Model model(gpio, config);
    model.initialise();
    REQUIRE(!model.toolLibraryEnabled());
    REQUIRE(!model.toolChangeUnavailable().empty());
}

TEST_CASE("Model:   measuring the reference tool again from another tool")
{
    ToolModel t("tools_reference");
    REQUIRE(t.model.startToolMeasurement(2).empty());
    t.touch(0.0, 10.0);
    t.touch(1.0, 10.5);
    REQUIRE(t.model.finishToolMeasurement("Tool 2", 0.0).empty());
    // With tool 2 in use, tool 1 is measured again, after its tip has been
    // changed: it's now 0.2 further in (towards the centre) than before
    REQUIRE(t.model.startToolMeasurement(1).empty());
    t.touch(0.0, 9.0);
    // (Tool 1's tip used to be 0.5 further out than tool 2's; it's now 0.3)
    t.touch(-1.0, 8.7);
    REQUIRE(t.model.finishToolMeasurement("Reference, new insert", 0.4).empty());
    const auto& library = t.model.toolLibrary();
    REQUIRE(library.current().number == 1);
    REQUIRE(library.find(1)->axis2OffsetMm == 0.0);
    REQUIRE(library.find(1)->description == "Reference, new insert");
    REQUIRE(library.find(2)->axis1OffsetMm == Approx(-1.0).margin(0.0011));
    REQUIRE(library.find(2)->axis2OffsetMm == Approx(-0.3).margin(0.0011));
    // Tool 1 is at the end it touched, which tool 2 read as Z 0
    REQUIRE(t.model.motorPosition(1) == Approx(0.0).margin(0.0011));
}

TEST_CASE("Tools:   the unknown tool, current but not in the library")
{
    mgo::ToolLibrary library;
    REQUIRE(library.currentIsKnown());
    REQUIRE(library.setCurrent(mgo::ToolLibrary::UNKNOWN_TOOL));
    REQUIRE(!library.currentIsKnown());
    REQUIRE(library.current().number == mgo::ToolLibrary::UNKNOWN_TOOL);
    REQUIRE(library.current().description == "Unknown tool");
    REQUIRE(!library.find(mgo::ToolLibrary::UNKNOWN_TOOL));
    // (Still only the reference tool in the library)
    REQUIRE(library.tools().size() == 1);
    // Kept in the file
    std::vector<std::string> errors;
    const auto read = mgo::ToolLibrary::fromText(library.toText(), errors);
    REQUIRE(errors.empty());
    REQUIRE(!read.currentIsKnown());
}

TEST_CASE("Model:   the unknown tool keeps the positions, until an axis is set with it")
{
    ToolModel t("tools_unknown");
    REQUIRE(t.model.startToolMeasurement(2).empty());
    t.touch(0.0, 10.0);
    t.touch(1.5, 10.4);
    REQUIRE(t.model.finishToolMeasurement("Tool 2", 0.0).empty());
    const long z2 = t.model.motorStep(1);
    const long x2 = t.model.motorStep(2);

    // To the unknown tool: nothing shifts, and the positions are still
    // tool 2's
    REQUIRE(t.model.toolChangeClears(mgo::ToolLibrary::UNKNOWN_TOOL) == std::pair { false, false });
    REQUIRE(t.model.selectTool(mgo::ToolLibrary::UNKNOWN_TOOL).empty());
    REQUIRE(!t.model.toolLibrary().currentIsKnown());
    REQUIRE(t.model.positionsTool() == 2);
    REQUIRE(t.model.motorStep(1) == z2);
    REQUIRE(t.model.motorStep(2) == x2);
    // Tools are measured from one in the library
    REQUIRE(!t.model.toolMeasurementUnavailable(3).empty());
    // Back to tool 2, nothing set meanwhile: as it was, feature and all
    REQUIRE(t.model.toolChangeClears(2) == std::pair { false, false });
    REQUIRE(t.model.selectTool(2).empty());
    REQUIRE(t.model.motorStep(1) == z2);
    REQUIRE(t.model.motorStep(2) == x2);
    REQUIRE(t.model.getWorkEndZ() == Approx(0.0));
    REQUIRE(t.model.getFeatureDiameterMm() == Approx(20.0));
    // Via the unknown tool to tool 1: shifted from tool 2's offsets
    REQUIRE(t.model.selectTool(mgo::ToolLibrary::UNKNOWN_TOOL).empty());
    REQUIRE(t.model.selectTool(1).empty());
    REQUIRE(t.model.motorPosition(1) == Approx(1.5).margin(0.0011));

    // With the unknown tool, Z is zeroed: Z's positions are now its, so
    // changing to tool 1 can't shift Z, and the work's end (set with tool
    // 1) goes. X is still tool 1's, so shifts as usual, keeping its diameter
    REQUIRE(t.model.selectTool(mgo::ToolLibrary::UNKNOWN_TOOL).empty());
    t.model.zero(1);
    t.model.markWorkEnd();
    REQUIRE(!t.model.positionsTool());
    REQUIRE(t.model.toolChangeClears(2) == std::pair { false, true });
    REQUIRE(t.model.selectTool(2).empty());
    REQUIRE(t.model.motorPosition(1) == Approx(0.0).margin(0.0001));
    REQUIRE(!t.model.getWorkEndZ());
    REQUIRE(t.model.getFeatureDiameterMm() == Approx(20.0));
    REQUIRE(t.model.motorStep(2) == x2);
    REQUIRE(t.model.positionsTool() == 2);

    // The unknown tool is saved as the one in use
    REQUIRE(t.model.selectTool(mgo::ToolLibrary::UNKNOWN_TOOL).empty());
    std::vector<std::string> errors;
    REQUIRE(!mgo::readToolLibrary(t.file.path, errors).currentIsKnown());
    REQUIRE(errors.empty());
}

TEST_CASE("Sound cues: the alarm and the alert")
{
    using mgo::Sound;
    using mgo::SoundCues;
    using mgo::SoundState;
    using State = mgo::MultiPass::State;
    SoundCues cues;
    SoundCues::Clock::time_point t {};
    const auto tick = [&](const SoundState& afterKeys, const SoundState& now) {
        t += std::chrono::milliseconds(50);
        return cues.update(afterKeys, now, t);
    };
    const SoundState quiet;
    REQUIRE(!tick(quiet, quiet));

    SECTION("A warning which appears by itself sounds the alarm, once")
    {
        const SoundState warned { .warning = "The spindle stopped" };
        REQUIRE(tick(quiet, warned) == Sound::Alarm);
        REQUIRE(!tick(warned, warned));
    }
    SECTION("A warning replying to a key has no sound")
    {
        const SoundState refused { .warning = "Stop the motors first" };
        REQUIRE(!tick(refused, refused));
    }
    SECTION("The same warning flickering on and off sounds only now and then")
    {
        const SoundState warned { .warning = "Spindle too fast" };
        REQUIRE(tick(quiet, warned) == Sound::Alarm);
        REQUIRE(!tick(quiet, quiet));
        REQUIRE(!tick(quiet, warned));
        t += SoundCues::WARNING_REPEAT_INTERVAL;
        REQUIRE(!tick(quiet, quiet));
        REQUIRE(tick(quiet, warned) == Sound::Alarm);
    }
    SECTION("A fault, a limit switch or a scale mismatch sounds the alarm, even during the keys")
    {
        const SoundState faulted { .faulted = true };
        REQUIRE(tick(faulted, faulted) == Sound::Alarm);
        REQUIRE(!tick(faulted, faulted));
        const SoundState limit { .limitSwitchTripped = true };
        REQUIRE(tick(quiet, limit) == Sound::Alarm);
        REQUIRE(!tick(limit, limit));
        const SoundState asked { .scaleMismatchAsks = 1 };
        REQUIRE(tick(quiet, asked) == Sound::Alarm);
        REQUIRE(!tick(asked, asked));
    }
    SECTION("A multi-pass pausing or finishing sounds the alert")
    {
        const SoundState cutting { .multiPassState = State::Returning };
        const SoundState paused { .multiPassState = State::Paused };
        const SoundState finished { .multiPassState = State::Finished };
        REQUIRE(tick(cutting, paused) == Sound::Alert);
        REQUIRE(!tick(paused, paused));
        REQUIRE(!tick(cutting, cutting));
        REQUIRE(tick(cutting, finished) == Sound::Alert);
        REQUIRE(!tick(finished, finished));
    }
    SECTION("Arriving at the start sounds the alert, but not being stopped on the way")
    {
        const SoundState moving { .movingToStart = true };
        const SoundState arrived { .atStart = true };
        REQUIRE(tick(moving, arrived) == Sound::Alert);
        REQUIRE(!tick(moving, quiet));
    }
    SECTION("The alarm wins over the alert")
    {
        const SoundState cutting { .multiPassState = State::Cutting };
        const SoundState stopped { .warning = "Multi-pass stopped: X stalled",
                                   .multiPassState = State::Finished };
        REQUIRE(tick(cutting, stopped) == Sound::Alarm);
    }
    SECTION("Finishing on the scale: a tick for each wait or move, and the double tick at the end")
    {
        const SoundState creeping { .scaleFinishTicks = 1 };
        REQUIRE(tick(quiet, creeping) == Sound::ScaleFinishTick);
        REQUIRE(!tick(creeping, creeping));
        // (A move started while the keys were acted on, e.g. a go-to which
        // creeps all the way, counts too)
        const SoundState correcting { .scaleFinishTicks = 2 };
        REQUIRE(tick(correcting, correcting) == Sound::ScaleFinishTick);
        const SoundState ended { .scaleFinishTicks = 2, .scaleFinishesEnded = 1 };
        REQUIRE(tick(correcting, ended) == Sound::ScaleFinished);
        REQUIRE(!tick(ended, ended));
        // Ending with a warning (e.g. still out after three corrections):
        // the alarm, not the double tick
        const SoundState gaveUp { .warning = "X is 0.050 mm from its target",
                                  .scaleFinishTicks = 2,
                                  .scaleFinishesEnded = 2 };
        REQUIRE(tick(ended, gaveUp) == Sound::Alarm);
    }
}

TEST_CASE("Approach ticks: faster nearing a manual axis's target, then the alert")
{
    using mgo::ApproachTicks;
    using mgo::Sound;
    using namespace std::chrono_literals;
    // The defaults: ticks from 2 mm or 1 s to go, every 500 ms there, and the
    // alert within 0.1 mm
    ApproachTicks ticks;
    ApproachTicks::Clock::time_point t {};
    double target = 0.0;
    // One tick of the run loop, with the axis toGo from the target (wound
    // towards it from above, so it's past below it)
    const auto step = [&](double toGo) {
        t += 50ms;
        return ticks.update(
            ApproachTicks::Approach { .targetMm = target, .toGoMm = toGo, .past = toGo < -0.02 },
            t);
    };
    struct Event {
        ApproachTicks::Clock::time_point time;
        double toGo;
        Sound sound;
    };
    // Winds at a steady speed (mm/s, towards the target if positive) from
    // one distance to go to another, a tick of the run loop at a time
    const auto wind = [&](double from, double to, double speed) {
        std::vector<Event> events;
        const double perStep = speed * 0.05;
        for (double toGo = from; perStep > 0 ? toGo >= to : toGo <= to; toGo -= perStep) {
            if (const auto sound = step(toGo)) {
                events.push_back({ t, toGo, *sound });
            }
        }
        return events;
    };
    const auto gaps = [](const std::vector<Event>& events) {
        std::vector<ApproachTicks::Clock::duration> result;
        for (std::size_t i = 1; i < events.size(); ++i) {
            if (events[i].sound == Sound::Tick && events[i - 1].sound == Sound::Tick) {
                result.push_back(events[i].time - events[i - 1].time);
            }
        }
        return result;
    };

    SECTION("No go-to, no sound")
    {
        for (int i = 0; i < 20; ++i) {
            t += 50ms;
            REQUIRE(!ticks.update(std::nullopt, t));
        }
    }
    SECTION("Creeping: ticks from 2 mm, then the alert at 0.1 mm, once")
    {
        const auto events = wind(3.0, -0.5, 0.5);
        REQUIRE(events.size() > 2);
        REQUIRE(events.front().sound == Sound::Tick);
        REQUIRE(events.front().toGo <= 2.0);
        REQUIRE(events.front().toGo > 1.97);
        REQUIRE(events.back().sound == Sound::Alert);
        REQUIRE(events.back().toGo <= 0.1);
        REQUIRE(events.back().toGo > 0.07);
        REQUIRE(
            std::count_if(
                events.begin(),
                events.end(),
                [](const Event& e) { return e.sound == Sound::Alert; })
            == 1);
        // (Faster as it gets closer)
        const auto g = gaps(events);
        REQUIRE(std::is_sorted(g.rbegin(), g.rend()));
        REQUIRE(g.front() > g.back());
    }
    SECTION("Winding fast: the ticks start at a second to go, well before 2 mm")
    {
        const auto events = wind(30.0, 0.5, 10.0);
        REQUIRE(!events.empty());
        REQUIRE(events.front().sound == Sound::Tick);
        REQUIRE(events.front().toGo <= 10.0);
        REQUIRE(events.front().toGo > 9.4);
        const auto g = gaps(events);
        REQUIRE(std::is_sorted(g.rbegin(), g.rend()));
        // (Never faster than once per run loop tick)
        REQUIRE(g.back() >= ApproachTicks::FASTEST_INTERVAL);
    }
    SECTION("Stopped short of the target, the ticks carry on, from the distance")
    {
        wind(3.0, 1.0, 2.0);
        // (Once the winding has left the speed's window)
        for (int i = 0; i < 10; ++i) {
            step(1.0);
        }
        std::vector<Event> stopped;
        for (int i = 0; i < 40; ++i) {
            if (const auto sound = step(1.0)) {
                stopped.push_back({ t, 1.0, *sound });
            }
        }
        // Halfway from 2 mm, so half the slowest interval
        const auto g = gaps(stopped);
        REQUIRE(g.size() >= 6);
        for (const auto gap : g) {
            REQUIRE(gap == 250ms);
        }
    }
    SECTION("Moving away gives no ticks, once its speed is known")
    {
        // (Stopped at 1.5 mm, it ticks)
        bool ticked = false;
        for (int i = 0; i < 10; ++i) {
            ticked = step(1.5) == Sound::Tick || ticked;
        }
        REQUIRE(ticked);
        const auto events = wind(1.5, 1.9, -1.0);
        for (const auto& e : events) {
            REQUIRE(e.toGo < 1.6);
        }
    }
    SECTION("Winding back out and in again ticks, and alerts, each time")
    {
        // (As when cutting to a depth: the go-to stays meanwhile)
        for (int cut = 0; cut < 3; ++cut) {
            const auto in = wind(1.5, 0.0, 1.0);
            REQUIRE(
                std::count_if(
                    in.begin(), in.end(), [](const Event& e) { return e.sound == Sound::Tick; })
                > 3);
            REQUIRE(in.back().sound == Sound::Alert);
            // Pulling back out is quiet
            REQUIRE(wind(0.0, 1.5, -2.0).empty());
        }
    }
    SECTION("The reading flickering about the near distance doesn't alert again")
    {
        REQUIRE(wind(1.0, 0.05, 1.0).back().sound == Sound::Alert);
        REQUIRE(wind(0.05, 0.18, -0.2).empty());
        REQUIRE(wind(0.18, 0.05, 0.2).empty());
    }
    SECTION("After going past, back out on the near side, it alerts again")
    {
        REQUIRE(wind(1.0, -0.1, 1.0).back().sound == Sound::Alert);
        REQUIRE(wind(-0.1, 1.0, -2.0).empty());
        REQUIRE(wind(1.0, 0.0, 1.0).back().sound == Sound::Alert);
    }
    SECTION("Going past within one tick still sounds the alert")
    {
        wind(1.0, 0.5, 1.0);
        REQUIRE(step(-0.1) == Sound::Alert);
        REQUIRE(wind(-0.1, -1.0, 1.0).empty());
    }
    SECTION("A go-to which starts within 0.1 mm has no sound at all")
    {
        REQUIRE(wind(0.08, -0.5, 0.5).empty());
    }
    SECTION("A new go-to starts again")
    {
        REQUIRE(wind(1.0, 0.0, 1.0).back().sound == Sound::Alert);
        target = 5.0;
        REQUIRE(step(1.0) == Sound::Tick);
        t += 50ms;
        REQUIRE(!ticks.update(std::nullopt, t));
        REQUIRE(step(1.0) == Sound::Tick);
    }
    SECTION("Other settings")
    {
        ticks = ApproachTicks(
            ApproachTicks::Settings {
                .startMm = 1.0, .startSeconds = 0.0, .nearMm = 0.05, .slowestInterval = 1000ms });
        const auto events = wind(20.0, 0.0, 10.0);
        REQUIRE(events.front().toGo <= 1.0);
        REQUIRE(events.front().toGo > 0.45);
        REQUIRE(events.back().sound == Sound::Alert);
        REQUIRE(events.back().toGo <= 0.05);
    }
}

TEST_CASE("Calculator: sums typed after = in a numeric entry")
{
    using mgo::calc::evaluate;
    mgo::calc::Context mm { .previous = 10.0,
                            .memory = { { "m1x", 4.5 }, { "m2x", 1.5 }, { "m3x", std::nullopt } },
                            .unit = "mm" };
    const auto value = [&mm](std::string_view text) {
        const auto v = evaluate(text, mm);
        INFO(text << ": " << (v ? "" : v.error()));
        REQUIRE(v.has_value());
        return *v;
    };
    const auto error = [&mm](std::string_view text) {
        const auto v = evaluate(text, mm);
        INFO(text);
        REQUIRE(!v.has_value());
        return v.error();
    };

    SECTION("Is it an expression?")
    {
        REQUIRE(mgo::calc::isExpression("=1+2"));
        REQUIRE(!mgo::calc::isExpression("12.5"));
        REQUIRE(!mgo::calc::isExpression(""));
    }
    SECTION("Arithmetic, with * and / before + and -")
    {
        REQUIRE(value("=1+2") == Approx(3.0));
        REQUIRE(value("=2+3*4") == Approx(14.0));
        REQUIRE(value("=10-4-3") == Approx(3.0)); // (left to right)
        REQUIRE(value("=12/4/3") == Approx(1.0));
        REQUIRE(value("=(2+3)*4") == Approx(20.0));
        REQUIRE(value("=((1+1))*(3)") == Approx(6.0));
        REQUIRE(value("=.5+5.") == Approx(5.5));
        REQUIRE(value("1+2") == Approx(3.0)); // (the = is optional here)
    }
    SECTION("Minus signs")
    {
        REQUIRE(value("=-5") == Approx(-5.0));
        REQUIRE(value("=-(2+3)") == Approx(-5.0));
        REQUIRE(value("=3*-2") == Approx(-6.0));
        REQUIRE(value("=3--2") == Approx(5.0));
        REQUIRE(value("=+4") == Approx(4.0));
    }
    SECTION("p is the value before, and pi")
    {
        REQUIRE(value("=p/2") == Approx(5.0));
        REQUIRE(value("=P-0.05") == Approx(9.95));
        REQUIRE(value("=2*pi") == Approx(6.283185));
        mm.previous = std::nullopt;
        REQUIRE(error("=p/2") == "p has no value here");
    }
    SECTION("Memory slots")
    {
        REQUIRE(value("=m1x-m2x") == Approx(3.0));
        REQUIRE(value("=(M1X+m2x)/2") == Approx(3.0));
        REQUIRE(error("=m3x+1") == "Mem 3 has no X");
        REQUIRE(error("=m7x") == "Unknown name: m7x");
    }
    SECTION("Inches and mm, in an entry in mm")
    {
        REQUIRE(value("=3/8in") == Approx(9.525));
        REQUIRE(value("=(1+1/8)in") == Approx(28.575));
        REQUIRE(value("=1in+2mm") == Approx(27.4));
        REQUIRE(value("=-1in") == Approx(-25.4));
        REQUIRE(value("=m1x+1/8in") == Approx(4.5 + 3.175));
        REQUIRE(value("=2*3/8in") == Approx(19.05));
        // " is inches too
        REQUIRE(value("=3/8\"") == Approx(9.525));
        REQUIRE(value("=(1+1/8)\"+2mm") == Approx(30.575));
        REQUIRE(value("=M1X+1\"") == Approx(29.9));
        REQUIRE(error("=\"") == "\" goes after a number");
        REQUIRE(error("=p in") == "Spaces can't be used");
        REQUIRE(error("=in") == "in goes after a number");
    }
    SECTION("In an entry in inches")
    {
        mm.unit = "in";
        REQUIRE(value("=1/8in") == Approx(0.125));
        REQUIRE(value("=25.4mm") == Approx(1.0));
        REQUIRE(value("=1/8\"") == Approx(0.125));
    }
    SECTION("Not in an entry which isn't a length")
    {
        mm.unit = "deg";
        REQUIRE(error("=1in") == "This isn't a length, so in can't be used");
        mm.unit = "";
        REQUIRE(error("=1mm") == "This isn't a length, so mm can't be used");
        REQUIRE(error("=1\"") == "This isn't a length, so \" can't be used");
        REQUIRE(value("=360/7") == Approx(51.428571));
    }
    SECTION("Mistakes")
    {
        REQUIRE(error("=") == "Type a sum after the =");
        REQUIRE(error("=(3+") == "The sum isn't finished");
        REQUIRE(error("=(3+4") == "A ( isn't closed");
        REQUIRE(error("=3+4)") == "A ) has no ( before it");
        REQUIRE(error("=2x3") == "Use * to multiply");
        REQUIRE(error("=2(3)") == "Use * to multiply");
        REQUIRE(error("=x") == "Use * to multiply");
        REQUIRE(error("=1/0") == "Dividing by zero");
        REQUIRE(error("=1/(2-2)") == "Dividing by zero");
        REQUIRE(error("=1.2.3") == "1.2.3 isn't a number");
        REQUIRE(error("=.") == ". isn't a number");
        REQUIRE(error("=foo") == "Unknown name: foo");
        REQUIRE(error("=1 + 2") == "Spaces can't be used");
        REQUIRE(error("=1+*2") == "* can't go there");
    }
    SECTION("Results as they go back into the entry")
    {
        using mgo::calc::formatResult;
        REQUIRE(formatResult(9.525) == "9.525");
        REQUIRE(formatResult(2.0) == "2");
        REQUIRE(formatResult(1.0 / 3.0) == "0.333333");
        REQUIRE(formatResult(-1.0 / 3.0) == "-0.333333");
        REQUIRE(formatResult(-0.0000001) == "0");
        REQUIRE(formatResult(0.0) == "0");
    }
}

TEST_CASE("Bolt holes: positions round the circle")
{
    mgo::BoltHolePositions here { .xHere = 10.0, .yHere = -5.0 };
    // Four holes on a 50 mm PCD about here, the first at the top, clockwise
    mgo::BoltHoleSetup setup { .holes = 4, .pcd = 50.0 };
    mgo::BoltHolePlan plan = mgo::planBoltHoles(setup, here);
    REQUIRE(plan.error.empty());
    REQUIRE(plan.centreX == Approx(10.0));
    REQUIRE(plan.centreY == Approx(-5.0));
    REQUIRE(plan.holes.size() == 4);
    // (+Y, then +X, -Y and -X)
    REQUIRE(plan.holes[0].x == Approx(10.0));
    REQUIRE(plan.holes[0].y == Approx(20.0));
    REQUIRE(plan.holes[1].x == Approx(35.0));
    REQUIRE(plan.holes[1].y == Approx(-5.0));
    REQUIRE(plan.holes[2].x == Approx(10.0));
    REQUIRE(plan.holes[2].y == Approx(-30.0));
    REQUIRE(plan.holes[3].x == Approx(-15.0));
    REQUIRE(plan.holes[3].y == Approx(-5.0));
    REQUIRE(plan.holes[1].angleDeg == Approx(90.0));

    // Anticlockwise, the second is at -X
    setup.clockwise = false;
    plan = mgo::planBoltHoles(setup, here);
    REQUIRE(plan.holes[1].x == Approx(-15.0));
    REQUIRE(plan.holes[1].angleDeg == Approx(270.0));

    // Six about 0, 0, the first at 30° (clockwise of +Y)
    setup
        = { .holes = 6, .pcd = 100.0, .firstAngleDeg = 30.0, .centre = mgo::BoltHoleCentre::Zero };
    plan = mgo::planBoltHoles(setup, here);
    REQUIRE(plan.centreX == 0.0);
    REQUIRE(plan.holes[0].x == Approx(25.0));
    REQUIRE(plan.holes[0].y == Approx(43.30127));
    REQUIRE(plan.holes[1].x == Approx(50.0));
    REQUIRE(plan.holes[1].y == Approx(0.0).margin(1e-9));
    // (Neighbours are a radius apart, with six)
    REQUIRE(mgo::boltHoleSpacingMm(setup) == Approx(50.0));
    // -30° is 330°
    setup.firstAngleDeg = -30.0;
    plan = mgo::planBoltHoles(setup, here);
    REQUIRE(plan.holes[0].angleDeg == Approx(330.0));
    REQUIRE(plan.holes[0].x == Approx(-25.0));
}

TEST_CASE("Bolt holes: what's needed, and the centre from a memory slot")
{
    mgo::BoltHolePositions positions { .xHere = 0.0,
                                       .yHere = std::nullopt,
                                       .xMemory = { 1.0, 2.0, std::nullopt },
                                       .yMemory = { std::nullopt, 3.0, 4.0 } };
    REQUIRE(
        mgo::planBoltHoles({ .pcd = 10.0 }, positions).error == "Type how many holes there are");
    REQUIRE(
        mgo::planBoltHoles({ .holes = 3 }, positions).error
        == "Type the pitch circle's diameter (PCD)");
    REQUIRE(!mgo::planBoltHoles({ .holes = 361, .pcd = 10.0 }, positions).error.empty());
    // Here, with Y unread
    REQUIRE(
        mgo::planBoltHoles({ .holes = 3, .pcd = 10.0 }, positions).error
        == "Y has no reading from its scale, so the centre isn't known");
    // Only Mem 2 has both
    REQUIRE(mgo::boltHoleCentreSlots(positions) == std::vector<std::size_t> { 1 });
    mgo::BoltHoleSetup setup {
        .holes = 3, .pcd = 10.0, .centre = mgo::BoltHoleCentre::Memory, .centreMemory = 0
    };
    REQUIRE(
        mgo::planBoltHoles(setup, positions).error
        == "Mem 1 needs both X and Y set to be the centre");
    setup.centreMemory = 1;
    const mgo::BoltHolePlan plan = mgo::planBoltHoles(setup, positions);
    REQUIRE(plan.error.empty());
    REQUIRE(plan.centreX == Approx(2.0));
    REQUIRE(plan.centreY == Approx(3.0));
    // The dialog's default keeps a slot only while it has both
    REQUIRE(mgo::defaultBoltHoleSetup(setup, positions).centre == mgo::BoltHoleCentre::Memory);
    setup.centreMemory = 2;
    REQUIRE(mgo::defaultBoltHoleSetup(setup, positions).centre == mgo::BoltHoleCentre::Here);
}

namespace {

// The mill's X, and Y (and optionally Z) as manual axes (on the simulated
// DRO sender)
std::map<std::string, std::string> boltHoleConfig(bool withZ)
{
    std::map<std::string, std::string> values { { "BoltHoles", "true" },
                                                { "Axis1Label", "X" },
                                                { "Axis2Label", "A" },
                                                { "Axis2DisplayUnits", "deg" },
                                                { "Axis3Kind", "manual" },
                                                { "Axis3Label", "Y" },
                                                { "Axis3Scale", "serial" },
                                                { "Axis3ScaleSerialLetter", "Y" },
                                                { "Axis3ScaleCountsPerMm", "100" } };
    if (withZ) {
        values.insert(
            { { "Axis4Kind", "manual" },
              { "Axis4Label", "Z" },
              { "Axis4Scale", "serial" },
              { "Axis4ScaleSerialLetter", "Z" },
              { "Axis4ScaleCountsPerMm", "100" } });
    }
    return values;
}

struct BoltHoleTestModel {
    explicit BoltHoleTestModel(bool withZ = false)
        : config(boltHoleConfig(withZ))
    {
    }
    TestConfigReader config;
    mgo::MockGpio gpio { false };
    mgo::Model model { gpio, config };
};

} // end anonymous namespace

TEST_CASE("Model:   bolt holes need the config, X in mm and a manual Y")
{
    {
        mgo::MockConfigReader config;
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(
            model.boltHolesUnavailable()
            == "Bolt holes aren't turned on (BoltHoles in the config file)");
    }
    {
        TestConfigReader config { { { "BoltHoles", "true" } } };
        mgo::MockGpio gpio(false);
        mgo::Model model(gpio, config);
        model.initialise();
        REQUIRE(
            model.boltHolesUnavailable()
            == "Bolt holes need a manual axis 3 (e.g. Y: Axis3Kind = manual)");
    }
    BoltHoleTestModel t;
    t.model.initialise();
    REQUIRE(t.model.boltHolesUnavailable().empty());
    const mgo::BoltHoleSetup setup { .holes = 4, .pcd = 20.0 };
    // (Only in the mode)
    REQUIRE(!t.model.setBoltHoleSetup(setup).empty());
    t.model.changeMode(mgo::Mode::BoltHoles);
    REQUIRE(t.model.setBoltHoleSetup(setup).empty());
    REQUIRE(t.model.boltHolesSet());
    // (Leaving the mode clears it, but the dialog starts with it next time)
    t.model.changeMode(mgo::Mode::None);
    REQUIRE(!t.model.boltHolesSet());
    REQUIRE(t.model.boltHoleDialogSetup().holes == 4);
}

TEST_CASE("Model:   bolt holes: Enter, n and p go round the holes")
{
    BoltHoleTestModel t;
    mgo::Model& model = t.model;
    model.initialise();
    model.changeMode(mgo::Mode::BoltHoles);
    // Four on a 20 mm PCD about X 0, Y 0 (where they are)
    REQUIRE(model.setBoltHoleSetup({ .holes = 4, .pcd = 20.0 }).empty());
    REQUIRE(model.boltHolePlan().centreX == Approx(0.0));
    REQUIRE(model.boltHolePlan().centreY == Approx(0.0).margin(0.005));
    // Nothing moves until asked
    REQUIRE(!model.boltHoleGoneTo());
    REQUIRE(!model.manualAxisGoTo(3));
    REQUIRE(!model.isMotorRunning(1));

    // n first goes to hole 1 (+Y): X is there already, so only Y is wound
    model.nextBoltHole();
    REQUIRE(model.boltHoleGoneTo());
    REQUIRE(model.currentBoltHole() == 0);
    REQUIRE(model.manualAxisGoTo(3)->targetMm == Approx(10.0));
    REQUIRE(model.axisStatus(1).find("Going to") == std::string::npos);
    // Then hole 2 (+X): X moves, and Y is wound to 0
    model.nextBoltHole();
    REQUIRE(model.currentBoltHole() == 1);
    REQUIRE(model.axisStatus(1) == "Going to 10.000");
    REQUIRE(model.manualAxisGoTo(3)->targetMm == Approx(0.0));
    // p goes back; and from the first, round to the last
    model.stopAllMotors();
    model.previousBoltHole();
    REQUIRE(model.currentBoltHole() == 0);
    model.stopAllMotors();
    model.previousBoltHole();
    REQUIRE(model.currentBoltHole() == 3);
    REQUIRE(model.axisStatus(1) == "Going to -10.000");
    // and n from the last, round to the first
    model.stopAllMotors();
    model.nextBoltHole();
    REQUIRE(model.currentBoltHole() == 0);
    // Enter goes to the current one again
    model.stopAllMotors();
    model.cancelManualAxisGoTos();
    model.goToBoltHole();
    REQUIRE(model.currentBoltHole() == 0);
    REQUIRE(model.manualAxisGoTo(3)->targetMm == Approx(10.0));
}

TEST_CASE("Model:   bolt holes: p first goes to the last hole")
{
    BoltHoleTestModel t;
    t.model.initialise();
    t.model.changeMode(mgo::Mode::BoltHoles);
    REQUIRE(t.model.setBoltHoleSetup({ .holes = 5, .pcd = 20.0 }).empty());
    t.model.previousBoltHole();
    REQUIRE(t.model.currentBoltHole() == 4);
    // (Outside the mode, n and p do nothing)
    t.model.stopAllMotors();
    t.model.changeMode(mgo::Mode::None);
    t.model.nextBoltHole();
    REQUIRE(!t.model.isMotorRunning(1));
}

TEST_CASE("Bolt holes: a depth needs Z, and which way is down comes from it")
{
    mgo::BoltHolePositions positions { .xHere = 0.0, .yHere = 0.0 };
    mgo::BoltHoleSetup setup { .holes = 3, .pcd = 10.0, .depth = -5.0 };
    REQUIRE(mgo::planBoltHoles(setup, positions).error == "There's no Z for a depth");
    positions.hasZ = true;
    REQUIRE(
        mgo::planBoltHoles(setup, positions).error
        == "Z has no reading from its scale, so the depth can't be watched");
    positions.zHere = -4.95;
    REQUIRE(
        mgo::planBoltHoles(setup, positions).error
        == "The depth is where Z is now: raise the drill clear of the work first");
    positions.zHere = 2.0;
    mgo::BoltHolePlan plan = mgo::planBoltHoles(setup, positions);
    REQUIRE(plan.error.empty());
    REQUIRE(plan.zStart == Approx(2.0));
    // Down is towards -5: below the start is positive
    REQUIRE(mgo::boltHoleZBelowStartMm(setup, plan, 1.0) == Approx(1.0));
    REQUIRE(mgo::boltHoleZBelowStartMm(setup, plan, 3.0) == Approx(-1.0));
    // With Z counting up as it goes down, the other way
    setup.depth = 10.0;
    plan = mgo::planBoltHoles(setup, positions);
    REQUIRE(mgo::boltHoleZBelowStartMm(setup, plan, 4.0) == Approx(2.0));
    // No depth, no start, and nothing is below it
    setup.depth.reset();
    plan = mgo::planBoltHoles(setup, positions);
    REQUIRE(!plan.zStart);
    REQUIRE(mgo::boltHoleZBelowStartMm(setup, plan, -100.0) == 0.0);
}

TEST_CASE("Model:   bolt holes with a depth: Z's go-to, and n and p wait for Z", "[timing]")
{
    BoltHoleTestModel t(true);
    mgo::Model& model = t.model;
    model.initialise();
    REQUIRE(model.manualAxis(4));
    // Polls (up to 5 s) until a condition holds
    const auto waitFor = [&model](const std::function<bool()>& condition) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            model.checkStatus();
            if (condition()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    };
    REQUIRE(waitFor([&] { return model.manualAxis(4)->positionMm().has_value(); }));
    model.changeMode(mgo::Mode::BoltHoles);
    // Four on a 20 mm PCD about X 0, Y 0, drilled to Z -5 (Z is at 0)
    REQUIRE(model.setBoltHoleSetup({ .holes = 4, .pcd = 20.0, .depth = -5.0 }).empty());

    // Hole 1 (X 0, Y 10): no Z go-to until Y is there
    model.nextBoltHole();
    REQUIRE(model.manualAxisGoTo(3));
    model.checkStatus();
    REQUIRE(!model.manualAxisGoTo(4));
    model.fakeMoveManualAxis(3, 10.0);
    REQUIRE(waitFor([&] { return model.manualAxisGoTo(4).has_value(); }));
    REQUIRE(model.manualAxisGoTo(4)->targetMm == Approx(-5.0));
    REQUIRE(model.boltHoleXThere());
    REQUIRE(model.boltHoleYThere());

    // Drilled: Z's go-to stays (a guide, e.g. for pecking), until the next
    // hole. n won't move X or Y with Z down
    model.fakeMoveManualAxis(4, -5.0);
    REQUIRE(waitFor([&] { return model.manualAxisGoTo(4) && model.manualAxisGoTo(4)->there; }));
    model.nextBoltHole();
    REQUIRE(model.currentBoltHole() == 0);
    REQUIRE(!model.isMotorRunning(1));
    REQUIRE(model.getWarning() == "Raise Z first: it's 5.00 below where it started (0.00)");
    // Back up (nearly to the start), it goes on to hole 2, and Z's go-to
    // waits for X and Y again
    model.fakeMoveManualAxis(4, -0.05);
    REQUIRE(waitFor([&] { return *model.boltHoleZBelowStartMm() < 0.1; }));
    model.nextBoltHole();
    REQUIRE(model.currentBoltHole() == 1);
    REQUIRE(!model.manualAxisGoTo(4));
    // (Space cancels the depth's go-to before it starts)
    model.stopAllMotors();
    model.cancelManualAxisGoTos();
    model.fakeMoveManualAxis(3, 0.0);
    REQUIRE(waitFor([&] { return model.boltHoleYThere(); }));
    model.checkStatus();
    REQUIRE(!model.manualAxisGoTo(4));
}
