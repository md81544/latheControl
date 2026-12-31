#include "joystick.h"

#include "keycodes.h"
#include "log.h" // IWYU pragma: keep (MGOLOG, in the Linux-only code)

#include <algorithm>
#include <cmath>

#ifdef __linux__
#include <cerrno>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/joystick.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace mgo {

namespace {

// Holding this button acts as a "shift" for the D-pad and left stick
constexpr unsigned JOYSTICK_SHIFT = 9;

} // end anonymous namespace

// ---------------------------------------------------------------------------
// JoystickKeyMapper
// ---------------------------------------------------------------------------

void JoystickKeyMapper::setMenuChord(unsigned button1, unsigned button2)
{
    m_menuChord = std::make_pair(button1, button2);
}

void JoystickKeyMapper::setRapidRange(RapidRange range)
{
    // (Never so low that a stick at rest could start a rapid, nor so high
    // that it can't be reached)
    m_rapidRange.start = std::clamp(range.start, 10.f, 99.f);
    m_rapidRange.full = std::min(range.full, 100.f);
}

bool JoystickKeyMapper::isChordButton(unsigned button) const
{
    return m_menuChord && (button == m_menuChord->first || button == m_menuChord->second);
}

std::vector<int>
JoystickKeyMapper::process(const std::vector<JoystickEvent>& events, Clock::time_point now)
{
    std::vector<int> keys;
    const auto addKey = [&keys](int k) {
        if (k != key::None) {
            keys.push_back(k);
        }
    };
    bool anyLiveEvents = false;
    for (const auto& e : events) {
        if (e.type == JoystickEvent::Type::Button) {
            if (e.number < m_buttons.size()) {
                const bool pressed = e.value != 0.f;
                const bool wasPressed = m_buttons.at(e.number);
                m_buttons.at(e.number) = pressed;
                if (e.initial) {
                    // (just recording the state when the device is opened)
                } else if (pressed && !wasPressed && isChordButton(e.number)) {
                    if (m_pendingChordButton && *m_pendingChordButton != e.number) {
                        // The other chord button was pressed moments ago:
                        // it's the chord, so toggle the menu (and neither
                        // button does its own thing)
                        m_pendingChordButton.reset();
                        addKey(key::TAB);
                    } else {
                        // Could be the start of the chord: hold its action back
                        m_pendingChordButton = e.number;
                        m_pendingSince = now;
                    }
                } else if (pressed && !wasPressed) {
                    addKey(buttonKey(e.number));
                } else if (!pressed && wasPressed && m_pendingChordButton == e.number) {
                    // Released before the other chord button was pressed, so it
                    // was just a press of this button: act on it now
                    m_pendingChordButton.reset();
                    addKey(buttonKey(e.number));
                }
            }
        } else if (e.number < m_axes.size()) {
            m_axes.at(e.number) = e.value;
        }
        if (!e.initial) {
            anyLiveEvents = true;
        }
    }
    // As with SFML, the sticks' state is only examined when there's been a
    // joystick event (so holding the D-pad nudges once, not continuously)
    if (anyLiveEvents) {
        // (Separately, so that letting go of the right stick always stops the
        // rapid at once, whatever the other controls are doing)
        addKey(rapidKey());
        addKey(stateKey());
    } else if (!events.empty()) {
        // Already pushed over when the device was opened: that isn't asking
        // for a rapid, so it must come back first
        m_rapidNeedsCentring
            = std::max(
                  std::abs(m_axes.at(static_cast<std::size_t>(JoystickAxis::Z))),
                  std::abs(m_axes.at(static_cast<std::size_t>(JoystickAxis::R))))
            >= m_rapidRange.release();
    }
    // A chord button held down, with no sign of the other: act on it now
    if (m_pendingChordButton && now - m_pendingSince >= CHORD_WINDOW) {
        addKey(buttonKey(*m_pendingChordButton));
        m_pendingChordButton.reset();
    }
    return keys;
}

void JoystickKeyMapper::reset()
{
    m_pendingChordButton.reset();
    m_buttons.fill(false);
    m_axes.fill(0.f);
    m_previousX = 0.f;
    m_previousY = 0.f;
    m_rapid.reset();
    m_rapidNeedsCentring = false;
}

int JoystickKeyMapper::buttonKey(unsigned button) const
{
    switch (button) {
        case 0:
            // big nudge
            return key::AltW;
        case 1:
            // big nudge
            return key::AltD;
        case 2:
            // big nudge
            return key::AltS;
        case 3:
            // big nudge
            return key::AltA;
        case 4:
            return key::LBRACKET;
        case 5:
            return key::SPACE;
        case 6:
            return key::RBRACKET;
        case 7:
            return key::ENTER;
        case 8:
            return key::a1_f;
        case 9:
            // This acts as a modifier, so we ignore this event here
            break;
        case 10:
            break;
        case 11:
            break;
        case 12:
            return key::m;
    }
    return key::None;
}

int JoystickKeyMapper::stateKey()
{
    const auto axis = [this](JoystickAxis a) { return m_axes.at(static_cast<std::size_t>(a)); };
    const bool shift = m_buttons.at(JOYSTICK_SHIFT);

    // Small Nudge via D-pad
    {
        constexpr float deadzone = 50.f;
        const float value = axis(JoystickAxis::PovX);
        if (value > deadzone) {
            return shift ? key::D : key::d;
        }
        if (value < -deadzone) {
            return shift ? key::A : key::a;
        }
    }
    {
        constexpr float deadzone = 40.f;
        const float value = axis(JoystickAxis::PovY);
        if (value > deadzone) {
            return shift ? key::S : key::s;
        }
        if (value < -deadzone) {
            return shift ? key::W : key::w;
        }
    }
    // Normal move via left stick. (Only acts when the stick is first pushed
    // fully over, not while it's held there)
    {
        constexpr float deadzone = 99.f;
        const float value = axis(JoystickAxis::X);
        if (!(m_previousX > deadzone && value > deadzone)
            && !(m_previousX < -deadzone && value < -deadzone)) {
            m_previousX = value;
            if (value > deadzone) {
                return key::js_right;
            }
            if (value < -deadzone) {
                return key::js_left;
            }
        }
    }
    {
        constexpr float deadzone = 99.f;
        const float value = axis(JoystickAxis::Y);
        if (!(m_previousY > deadzone && value > deadzone)
            && !(m_previousY < -deadzone && value < -deadzone)) {
            m_previousY = value;
            if (value > deadzone) {
                // "shift" plus down = retract
                if (shift) {
                    return key::r;
                }
                return key::js_down;
            }
            if (value < -deadzone) {
                return key::js_up;
            }
        }
    }
    return key::None;
}

int JoystickKeyMapper::rapidKey()
{
    // Rapid motion via right stick. Letting go of the stick stops the motion
    // (a "dead man" control)
    const float z = m_axes.at(static_cast<std::size_t>(JoystickAxis::Z));
    const float r = m_axes.at(static_cast<std::size_t>(JoystickAxis::R));
    const float furthest = std::max(std::abs(z), std::abs(r));
    if (m_rapid) {
        // Only the way it was first pushed counts until it's let go, so a
        // stick held a little off straight can't stop the rapid or start the
        // other axis
        if (rapidPosition() >= m_rapidRange.release()) {
            return key::None;
        }
        m_rapid.reset();
        // (Slowing down, if it can: see key::RAPID_RELEASED)
        m_rapidNeedsCentring = furthest >= m_rapidRange.release();
        return key::RAPID_RELEASED;
    }
    if (m_rapidNeedsCentring) {
        m_rapidNeedsCentring = furthest >= m_rapidRange.release();
        return key::None;
    }
    if (furthest < m_rapidRange.start) {
        return key::None;
    }
    if (std::abs(z) >= std::abs(r)) {
        m_rapid = Rapid { JoystickAxis::Z, z > 0.f };
        return z > 0.f ? key::js_rapid_right : key::js_rapid_left;
    }
    m_rapid = Rapid { JoystickAxis::R, r > 0.f };
    return r > 0.f ? key::js_rapid_down : key::js_rapid_up;
}

float JoystickKeyMapper::rapidPosition() const
{
    const float value = m_axes.at(static_cast<std::size_t>(m_rapid->axis));
    return m_rapid->positive ? value : -value;
}

std::optional<double> JoystickKeyMapper::rapidAmount() const
{
    if (!m_rapid) {
        return std::nullopt;
    }
    if (m_rapidRange.full <= m_rapidRange.start) {
        return 1.0;
    }
    return std::clamp(
        (rapidPosition() - m_rapidRange.start) / (m_rapidRange.full - m_rapidRange.start),
        0.f,
        1.f);
}

// ---------------------------------------------------------------------------
// Joystick (Linux joystick device)
// ---------------------------------------------------------------------------

Joystick::Joystick(
    std::string devicePath,
    std::optional<std::pair<unsigned, unsigned>> menuChord,
    JoystickKeyMapper::RapidRange rapidRange)
    : m_devicePath(std::move(devicePath))
{
    m_mapper.setRapidRange(rapidRange);
    if (menuChord) {
        m_mapper.setMenuChord(menuChord->first, menuChord->second);
    }
}

Joystick::~Joystick()
{
    closeDevice();
}

#ifdef __linux__

void Joystick::tryOpen()
{
    constexpr auto retryInterval = std::chrono::seconds(2);
    const auto now = std::chrono::steady_clock::now();
    if (now < m_nextOpenAttempt) {
        return;
    }
    m_nextOpenAttempt = now + retryInterval;
    m_fd = ::open(m_devicePath.c_str(), O_RDONLY | O_NONBLOCK);
    if (m_fd < 0) {
        return; // not plugged in; try again later
    }
    // The driver numbers the axes it has consecutively; the axis map tells us
    // which physical axis (ABS_X etc) each one is. We name them as SFML did.
    __u8 axisCount = 0;
    ::ioctl(m_fd, JSIOCGAXES, &axisCount);
    std::array<__u8, ABS_CNT> axisMap {};
    ::ioctl(m_fd, JSIOCGAXMAP, axisMap.data());
    m_axisMap.assign(axisCount, -1);
    for (unsigned n = 0; n < axisCount && n < axisMap.size(); ++n) {
        JoystickAxis axis = JoystickAxis::Count;
        switch (axisMap.at(n)) {
            case ABS_X:
                axis = JoystickAxis::X;
                break;
            case ABS_Y:
                axis = JoystickAxis::Y;
                break;
            case ABS_Z:
            case ABS_THROTTLE:
                axis = JoystickAxis::Z;
                break;
            case ABS_RZ:
            case ABS_RUDDER:
                axis = JoystickAxis::R;
                break;
            case ABS_RX:
                axis = JoystickAxis::U;
                break;
            case ABS_RY:
                axis = JoystickAxis::V;
                break;
            case ABS_HAT0X:
                axis = JoystickAxis::PovX;
                break;
            case ABS_HAT0Y:
                axis = JoystickAxis::PovY;
                break;
            default:
                break;
        }
        if (axis != JoystickAxis::Count) {
            m_axisMap.at(n) = static_cast<int>(axis);
        }
    }
    std::array<char, 128> name {};
    ::ioctl(m_fd, JSIOCGNAME(name.size() - 1), name.data());
    MGOLOG("Joystick connected: " << name.data() << " (" << m_devicePath << ")");
}

void Joystick::closeDevice()
{
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
}

std::vector<int> Joystick::poll()
{
    if (m_fd < 0) {
        tryOpen();
        if (m_fd < 0) {
            return {};
        }
    }
    std::vector<JoystickEvent> events;
    js_event e {};
    for (;;) {
        const ssize_t n = ::read(m_fd, &e, sizeof(e));
        if (n == static_cast<ssize_t>(sizeof(e))) {
            const bool initial = e.type & JS_EVENT_INIT;
            const auto type = e.type & ~JS_EVENT_INIT;
            if (type == JS_EVENT_BUTTON) {
                events.push_back(
                    { JoystickEvent::Type::Button, e.number, e.value ? 1.f : 0.f, initial });
            } else if (
                type == JS_EVENT_AXIS && e.number < m_axisMap.size()
                && m_axisMap.at(e.number) >= 0) {
                // Scaled to -100 to 100, as SFML did
                events.push_back(
                    { JoystickEvent::Type::Axis,
                      static_cast<unsigned>(m_axisMap.at(e.number)),
                      e.value * 100.f / 32767.f,
                      initial });
            }
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break; // no more events for now
        }
        // The device has gone (e.g. unplugged). Stop any motion it may have
        // started, as we'll no longer see the stick being released
        MGOLOG("Joystick disconnected (" << m_devicePath << ")");
        closeDevice();
        auto keys = m_mapper.process(events, JoystickKeyMapper::Clock::now());
        m_mapper.reset();
        keys.push_back(key::SPACE);
        return keys;
    }
    return m_mapper.process(events, JoystickKeyMapper::Clock::now());
}

#else // not Linux: no joystick support

void Joystick::tryOpen() { }

void Joystick::closeDevice() { }

std::vector<int> Joystick::poll()
{
    return {};
}

#endif

} // namespace mgo
