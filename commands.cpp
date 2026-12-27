#include "commands.h"

#include "configreader.h"
#include "keycodes.h"
#include "model.h"

#include <cctype>

#include <fmt/format.h>

namespace mgo {

namespace {

// Bits added to a key code by the axis leader keys (see
// Controller::processLeaderKeyModeKeyPress())
constexpr int AXIS1_LEADER_BIT = 0x1000;
constexpr int AXIS2_LEADER_BIT = 0x2000;
constexpr int ALL_AXES_LEADER_BIT = 0x4000;
constexpr int AXIS3_LEADER_BIT = 0x8000;
constexpr int AXIS4_LEADER_BIT = 0x20000;
constexpr int LEADER_BITS = AXIS1_LEADER_BIT | AXIS2_LEADER_BIT | ALL_AXES_LEADER_BIT
    | AXIS3_LEADER_BIT | AXIS4_LEADER_BIT;

// The name of a single key (without leader keys), e.g. "Ctrl+c"
std::string keyName(int k)
{
    if (k & key::ALT) {
        return "Alt+" + keyName(k & ~key::ALT);
    }
    if (k & key::SHIFT) {
        return "Shift+" + keyName(k & ~key::SHIFT);
    }
    if (k & key::CTRL) {
        return "Ctrl+" + keyName(k & ~key::CTRL);
    }
    if (k >= key::a && k <= key::z) {
        return std::string(1, static_cast<char>(k));
    }
    if (k >= key::A && k <= key::Z) {
        return "Shift+" + std::string(1, static_cast<char>(k - key::A + key::a));
    }
    if (k >= key::ZERO && k <= key::NINE) {
        return std::string(1, static_cast<char>(k));
    }
    if (k >= key::F1 && k <= key::F12) {
        return fmt::format("F{}", k - key::F1 + 1);
    }
    switch (k) {
        case key::ENTER:
            return "Enter";
        case key::SPACE:
            return "Space";
        case key::ESC:
            return "Esc";
        case key::DELETE:
            return "Delete";
        case key::BACKSPACE:
            return "Backspace";
        case key::LEFT:
            return "Left";
        case key::RIGHT:
            return "Right";
        case key::UP:
            return "Up";
        case key::DOWN:
            return "Down";
        case key::ASTERISK:
            return "*";
        default:
            // Other keys are their own ASCII character ([ ] , . - = : \ |)
            if (k > 32 && k < 127) {
                return std::string(1, static_cast<char>(k));
            }
            return "?";
    }
}

// The mode a key starts or belongs to, as named in the config's
// DisabledModes, or empty if it isn't one which can be disabled. Threading's
// passes and its auto-retract go with it
std::string_view modeNameForKey(int k)
{
    switch (k) {
        case key::threadingMode:
        case key::threadingPasses:
        case key::toggleThreadingAutoRetract:
            return "threading";
        case key::taperMode:
            return "taper";
        case key::h:
        case key::H:
            return "chamfer";
        case key::multiPassMode:
            return "multipass";
        case key::knurlingMode:
            return "knurling";
        default:
            return {};
    }
}

std::string leaderKeyName(const IConfigReader& config, const std::string& setting, long defaultKey)
{
    const long k = static_cast<long>(config.readLong(setting, defaultKey));
    return keyName(static_cast<int>(k));
}

// Builds the command list, leaving out commands for disabled axes
class CommandListBuilder {
public:
    CommandListBuilder(const IConfigReader& config, bool axis2Off)
        : m_axis2Off(axis2Off)
        , m_axis1Enabled(!config.readBool("DisableAxis1", false))
        , m_axis2Enabled(!config.readBool("DisableAxis2", false))
        , m_axis3Enabled(config.read("Axis3Kind", "none") == "manual")
        , m_axis4Enabled(config.read("Axis4Kind", "none") == "manual")
        , m_config(config)
    {
    }

    // axes: which axes the command needs (bit 0 = axis 1, bit 1 = axis 2,
    // bits 2 and 3 = the manual axes 3 and 4)
    // hotkey: optional menu hotkey (lower case), or 0
    void
    add(const std::string& category,
        const std::string& description,
        int key,
        int axes,
        std::function<bool(const Model&)> available = nullptr,
        char hotkey = 0,
        bool isToggle = false)
    {
        // (Axis 2's own commands: those for both axes skip it, or say it's off)
        if (m_axis2Off && axes == 2) {
            return;
        }
        if (((axes & 1) && !m_axis1Enabled) || ((axes & 2) && !m_axis2Enabled)
            || ((axes & 4) && !m_axis3Enabled) || ((axes & 8) && !m_axis4Enabled)
            || keyDisabledByConfig(key, m_config)) {
            return;
        }
        Command c { category, description, key };
        if (available) {
            c.available = std::move(available);
        }
        c.hotkey = hotkey;
        c.isToggle = isToggle;
        m_commands.push_back(std::move(c));
    }

    std::vector<Command> take()
    {
        return std::move(m_commands);
    }

private:
    bool m_axis2Off;
    bool m_axis1Enabled;
    bool m_axis2Enabled;
    bool m_axis3Enabled;
    bool m_axis4Enabled;
    const IConfigReader& m_config;
    std::vector<Command> m_commands;
};

constexpr int AXIS1 = 1;
constexpr int AXIS2 = 2;
constexpr int BOTH = AXIS1 | AXIS2;
constexpr int AXIS3 = 4;
constexpr int AXIS4 = 8;
constexpr int NONE = 0;

} // end anonymous namespace

bool modeDisabled(const IConfigReader& config, std::string_view mode)
{
    // A list such as "threading, taper": split on commas and spaces
    const std::string list = config.read("DisabledModes", "");
    std::size_t i = 0;
    while (i < list.size()) {
        while (i < list.size()
               && (list[i] == ',' || std::isspace(static_cast<unsigned char>(list[i])))) {
            ++i;
        }
        std::size_t end = i;
        while (end < list.size() && list[end] != ','
               && !std::isspace(static_cast<unsigned char>(list[end]))) {
            ++end;
        }
        if (end > i) {
            std::string name = list.substr(i, end - i);
            for (char& ch : name) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            if (name == mode) {
                return true;
            }
        }
        i = end;
    }
    return false;
}

bool keyDisabledByConfig(int key, const IConfigReader& config)
{
    const std::string_view mode = modeNameForKey(key);
    return !mode.empty() && modeDisabled(config, mode);
}

char categoryHotkey(const std::string& category)
{
    // Modes is M (it's likely to be the most used); the others use a letter
    // from their name not taken by another
    static const std::vector<std::pair<std::string, char>> hotkeys {
        { "Move", 'v' },       { "Nudge", 'n' },  { "Speed", 's' },   { "Memory", 'e' },
        { "Position", 'p' },   { "Modes", 'm' },  { "Feature", 'f' }, { "Tool library", 't' },
        { "Axis locks", 'l' }, { "System", 'y' },
    };
    for (const auto& [name, hotkey] : hotkeys) {
        if (name == category) {
            return hotkey;
        }
    }
    return 0;
}

namespace {

// Whether a command is only chosen from the menu (it has no shortcut)
bool menuOnly(int k)
{
    switch (k) {
        case key::threadingMode:
        case key::taperMode:
        case key::retractionSetup:
        case key::radiusEndMode:
        case key::radiusShoulderMode:
        case key::multiPassMode:
        case key::knurlingMode:
        case key::gearCuttingMode:
        case key::boltHoleMode:
        case key::measureAxis1Backlash:
        case key::finishAxis1Backlash:
        case key::toggleAxis2Off:
        case key::toggleAxis1FinishOnScale:
        case key::toggleAxis2FinishOnScale:
        case key::threadingPasses:
        case key::toggleThreadingAutoRetract:
        case key::clearLimitTrip:
        case key::clearFeature:
        case key::featureStart:
        case key::featureStartExact:
        case key::featureDiameter:
        case key::featureEnd:
        case key::featureEndExact:
        case key::toolNew:
        case key::toolMeasureAgain:
        case key::toolTouch:
        case key::toolCancelMeasuring:
        case key::toolEdit:
            return true;
        default:
            return false;
    }
}

} // end anonymous namespace

std::string shortcutText(int k, const IConfigReader& config)
{
    if (menuOnly(k)) {
        return "";
    }
    // (A Ctrl or Alt key may follow a leader, e.g. "z Ctrl+c": keyName()
    // gives those)
    if (k & ALL_AXES_LEADER_BIT) {
        return "\\ " + keyName(k & ~ALL_AXES_LEADER_BIT);
    }
    if (k & AXIS4_LEADER_BIT) {
        return leaderKeyName(config, "Axis4Leader", 0) + " " + keyName(k & ~AXIS4_LEADER_BIT);
    }
    if (k & AXIS3_LEADER_BIT) {
        return leaderKeyName(config, "Axis3Leader", 0) + " " + keyName(k & ~AXIS3_LEADER_BIT);
    }
    if (k & AXIS2_LEADER_BIT) {
        return leaderKeyName(config, "Axis2Leader", 120) + " " + keyName(k & ~AXIS2_LEADER_BIT);
    }
    if (k & AXIS1_LEADER_BIT) {
        return leaderKeyName(config, "Axis1Leader", 122) + " " + keyName(k & ~AXIS1_LEADER_BIT);
    }
    return keyName(k);
}

std::string followUpKeyName(int k)
{
    return keyName(k & ~LEADER_BITS);
}

std::vector<const Command*> commandsForLeader(const std::vector<Command>& commands, KeyMode mode)
{
    std::vector<const Command*> result;
    for (const auto& c : commands) {
        const int k = c.key;
        // (Nor do the menu-only commands, whose codes can look as if they
        // have an axis leader's bit set)
        if (menuOnly(k)) {
            continue;
        }
        int leaderBit = 0;
        switch (mode) {
            case KeyMode::Axis1:
                leaderBit = AXIS1_LEADER_BIT;
                break;
            case KeyMode::Axis2:
                leaderBit = AXIS2_LEADER_BIT;
                break;
            case KeyMode::AxisAll:
                leaderBit = ALL_AXES_LEADER_BIT;
                break;
            case KeyMode::Axis3:
                leaderBit = AXIS3_LEADER_BIT;
                break;
            case KeyMode::Axis4:
                leaderBit = AXIS4_LEADER_BIT;
                break;
            case KeyMode::None:
                break;
        }
        // (Only that leader's bit, and no other's)
        if (leaderBit != 0 && (k & LEADER_BITS) == leaderBit) {
            result.push_back(&c);
        }
    }
    return result;
}

bool keyAllowedInCurrentMode(int k, const Model& model)
{
    // (Shift+Enter is allowed whenever Enter is)
    k &= ~key::SHIFT;
    // A mode the config has turned off (DisabledModes): not in the menu, and
    // its keys do nothing
    if (keyDisabledByConfig(k, model.config())) {
        return false;
    }
    // Clearing the warning moves nothing, so it's allowed whatever is going on
    if (k == key::F9) {
        return true;
    }
    // The mode means some keys are ignored, for instance in
    // threading, you cannot change the speed of the z-axis as
    // that would affect the thread pitch
    // After a limit switch has stopped the motors, nothing else may move
    // them until the stop is cleared (so e.g. repeated nudges into the
    // switch can't go unnoticed): only stopping, clearing it, and keys which
    // don't move anything
    if (model.limitSwitchTripped()) {
        switch (k) {
            case key::CtrlQ:
            case key::ESC:
            case key::SPACE:
            case key::clearLimitTrip:
            case key::u:
            case key::ASTERISK:
            case key::toggleThreadingAutoRetract:
            case key::toggleAxis1FinishOnScale:
            case key::toggleAxis2FinishOnScale:
                return true;
            default:
                return false;
        }
    }
    // While measuring the backlash, nothing else may move the axes (it moves
    // X back and forth, comparing it with the scale): only stopping it, and
    // keys which don't move anything. Nor while an axis's scale and motor
    // disagree, until the user has said which to believe
    if (model.isMeasuringBacklash() || model.anyScaleMismatch()) {
        switch (k) {
            case key::CtrlQ:
            case key::ESC:
            case key::SPACE:
            case key::u:
            case key::U:
                return true;
            default:
                return false;
        }
    }
    // While measuring a tool, the axes can be moved (to touch the work), but
    // nothing else may change positions or modes until it's finished or
    // cancelled. (Enter records each touch, and Esc cancels.) No leader keys,
    // so the axes' own commands (e.g. a zero) can't follow them
    if (model.isMeasuringTool()) {
        switch (k) {
            case key::CtrlQ:
            case key::ESC:
            case key::ENTER:
            case key::SPACE:
            case key::toolTouch:
            case key::toolCancelMeasuring:
            case key::LEFT:
            case key::RIGHT:
            case key::UP:
            case key::DOWN:
            case key::AltLeft:
            case key::AltRight:
            case key::AltUp:
            case key::AltDown:
            case key::a:
            case key::A:
            case key::AltA:
            case key::d:
            case key::D:
            case key::AltD:
            case key::w:
            case key::W:
            case key::AltW:
            case key::s:
            case key::S:
            case key::AltS:
            case key::EQUALS:
            case key::MINUS:
            case key::ONE:
            case key::TWO:
            case key::THREE:
            case key::FOUR:
            case key::FIVE:
            case key::SIX:
            case key::SEVEN:
            case key::EIGHT:
            case key::NINE:
            case key::ZERO:
            case key::js_left:
            case key::js_right:
            case key::js_up:
            case key::js_down:
            case key::js_rapid_left:
            case key::js_rapid_right:
            case key::js_rapid_up:
            case key::js_rapid_down:
            case key::u:
            case key::U:
                return true;
            default:
                return false;
        }
    }
    // Always allow certain keys:
    if (k == key::CtrlQ || k == key::ESC || k == key::ENTER) {
        return true;
    }
    // While a multi-pass is running (or paused between passes), anything else
    // moving an axis would upset it. Space stops it; the speeds can be changed
    // (Z's is used for the next cut); and the units shown. While it's paused,
    // X can be nudged: the next pass steps over from there. (Not the Alt
    // nudges: releasing Alt stops everything, which would end the multi-pass)
    // (In multi-pass mode, or threading passes in threading mode)
    if (model.multiPass().inProgress()) {
        if (model.multiPass().state() == MultiPass::State::Paused
            && (k == key::w || k == key::W || k == key::s || k == key::S)) {
            return true;
        }
        // An axis may be re-based from its scale while paused (where that's
        // allowed: see Model::canRebaseFromScale()), as the next pass moves
        // axis 1 to its start, and feeds axis 2 to its depth, from wherever
        // that leaves them. (And so their leader keys, which come first)
        if (model.multiPass().state() == MultiPass::State::Paused
            && (k == key::a1_b || k == key::a2_b
                || k == static_cast<int>(model.config().readLong("Axis1Leader", 122L))
                || k == static_cast<int>(model.config().readLong("Axis2Leader", 120L)))) {
            return true;
        }
        // Between spring passes, Z can move too (e.g. off the end, to try the
        // nut on): Enter moves back before the next pass. (Not between the
        // threading passes themselves)
        if (model.multiPass().state() == MultiPass::State::Paused && model.springPasses()
            && (k == key::LEFT || k == key::RIGHT)) {
            return true;
        }
        switch (k) {
            case key::SPACE:
            case key::EQUALS:
            case key::MINUS:
            case key::ONE:
            case key::TWO:
            case key::THREE:
            case key::FOUR:
            case key::FIVE:
            case key::SIX:
            case key::SEVEN:
            case key::EIGHT:
            case key::NINE:
            case key::ZERO:
            case key::u:
            case key::U:
            case key::toggleThreadingAutoRetract:
            case key::toggleAxis1FinishOnScale:
            case key::toggleAxis2FinishOnScale:
                return true;
            default:
                return false;
        }
    }
    // Don't allow any x movement when retracted
    if (model.getIsAxis2Retracted()
        && (k == key::UP || k == key::DOWN || k == key::W || k == key::w || k == key::s
            || k == key::S)) {
        return false;
    }
    return true;
}

bool keyNeedsAxis2(int k)
{
    if (key::axisOfKey(k) == 2) {
        return true;
    }
    switch (k) {
        case key::UP:
        case key::DOWN:
        case key::AltUp:
        case key::AltDown:
        case key::w:
        case key::W:
        case key::AltW:
        case key::s:
        case key::S:
        case key::AltS:
        case key::js_up:
        case key::js_down:
        case key::js_rapid_up:
        case key::js_rapid_down:
        // (Its speed presets)
        case key::SIX:
        case key::SEVEN:
        case key::EIGHT:
        case key::NINE:
        case key::ZERO:
        case key::r:
        case key::R:
        case key::h: // (the quick chamfer)
        case key::H:
        case key::retractionSetup:
        case key::threadingMode:
        case key::taperMode:
        case key::radiusEndMode:
        case key::radiusShoulderMode:
        case key::knurlingMode:
            return true;
        default:
            // (Gear cutting says so itself: see Model::gearCuttingUnavailable())
            return false;
    }
}

bool isAvailable(const Command& command, const Model& model)
{
    return keyAllowedInCurrentMode(command.key, model) && command.available(model);
}

std::vector<Command> buildCommands(
    const IConfigReader& config,
    DisplayUnits units,
    bool threadingAutoRetract,
    bool axis1FinishOnScale,
    bool axis2FinishOnScale,
    bool axis2Off)
{
    const std::string a1 = config.read("Axis1Label", "Z");
    const std::string a2 = config.read("Axis2Label", "X");
    const std::string a3 = config.read("Axis3Label", "Y");
    const std::string a4 = config.read("Axis4Label", "Z");
    const std::string u1 = config.read("Axis1DisplayUnits", "mm");
    const std::string u2 = config.read("Axis2DisplayUnits", "mm");
    const bool imperial = units == DisplayUnits::Imperial;
    // An amount in mm on an axis (whose units are axisUnits), as displayed:
    // axes measured in mm are shown in the display units
    const auto amount = [imperial](double mm, const std::string& axisUnits) {
        if (axisUnits == "mm" && imperial) {
            return fmt::format("{:.4f}in", mm / MM_PER_INCH);
        }
        return fmt::format("{}{}", mm, axisUnits);
    };
    const auto speed = [imperial](double mmPerMin, const std::string& axisUnits) {
        if (axisUnits == "mm" && imperial) {
            return fmt::format("{:.3g} in/min", mmPerMin / MM_PER_INCH);
        }
        return fmt::format("{} {}/min", mmPerMin, axisUnits);
    };

    // (Neither locked nor freed: see Model::axisHold())
    const auto axis1Free
        = [](const Model& m) { return !m.isAxisLocked(1) && m.axisHold(1) == Model::AxisHold::Held; };
    const auto axis2Free
        = [](const Model& m) { return !m.isAxisLocked(2) && m.axisHold(2) == Model::AxisHold::Held; };
    // Axis 1's speed is driven by the spindle when threading
    const auto axis1SpeedAdjustable = [](const Model& m) { return m.getMode() != Mode::Threading; };
    const auto speedPresetsAllowed = [](const Model& m) { return m.getMode() != Mode::Threading; };

    CommandListBuilder b(config, axis2Off);

    std::string c = "Move";
    b.add(c, fmt::format("Move {} left (again to stop)", a1), key::LEFT, AXIS1, axis1Free);
    b.add(c, fmt::format("Move {} right (again to stop)", a1), key::RIGHT, AXIS1, axis1Free);
    b.add(c, fmt::format("Move {} in (again to stop)", a2), key::UP, AXIS2, axis2Free);
    b.add(c, fmt::format("Move {} out (again to stop)", a2), key::DOWN, AXIS2, axis2Free);
    b.add(c, "Stop all motors", key::SPACE, NONE);
    // (Not Esc, which leaves the mode, e.g. ending a multi-pass)
    b.add(
        c, "Clear the warning", key::F9, NONE, [](const Model& m) { return m.warningClearable(); });

    c = "Nudge";
    b.add(c, fmt::format("{} left {}", a1, amount(0.05, u1)), key::a, AXIS1, axis1Free);
    b.add(c, fmt::format("{} left {}", a1, amount(0.01, u1)), key::A, AXIS1, axis1Free);
    b.add(c, fmt::format("{} left {}", a1, amount(0.1, u1)), key::AltA, AXIS1, axis1Free);
    b.add(c, fmt::format("{} right {}", a1, amount(0.05, u1)), key::d, AXIS1, axis1Free);
    b.add(c, fmt::format("{} right {}", a1, amount(0.01, u1)), key::D, AXIS1, axis1Free);
    b.add(c, fmt::format("{} right {}", a1, amount(0.1, u1)), key::AltD, AXIS1, axis1Free);
    b.add(c, fmt::format("{} in {}", a2, amount(0.05, u2)), key::w, AXIS2, axis2Free);
    b.add(c, fmt::format("{} in {}", a2, amount(0.01, u2)), key::W, AXIS2, axis2Free);
    b.add(c, fmt::format("{} in {}", a2, amount(0.1, u2)), key::AltW, AXIS2, axis2Free);
    b.add(c, fmt::format("{} out {}", a2, amount(0.05, u2)), key::s, AXIS2, axis2Free);
    b.add(c, fmt::format("{} out {}", a2, amount(0.01, u2)), key::S, AXIS2, axis2Free);
    b.add(c, fmt::format("{} out {}", a2, amount(0.1, u2)), key::AltS, AXIS2, axis2Free);

    c = "Speed";
    b.add(c, fmt::format("{} faster", a1), key::EQUALS, AXIS1, axis1SpeedAdjustable);
    b.add(c, fmt::format("{} slower", a1), key::MINUS, AXIS1, axis1SpeedAdjustable);
    for (int n = 0; n < 5; ++n) {
        const double presetSpeed = Model::speedPreset(config, 1, n + 1);
        b.add(
            c,
            fmt::format("{} speed preset {}: {}", a1, n + 1, speed(presetSpeed, u1)),
            key::ONE + n,
            AXIS1,
            speedPresetsAllowed);
    }
    b.add(c, fmt::format("{} faster", a2), key::a2_EQUALS, AXIS2);
    b.add(c, fmt::format("{} slower", a2), key::a2_MINUS, AXIS2);
    const std::vector<int> axis2PresetKeys {
        key::SIX, key::SEVEN, key::EIGHT, key::NINE, key::ZERO
    };
    for (int n = 0; n < 5; ++n) {
        const double presetSpeed = Model::speedPreset(config, 2, n + 1);
        b.add(
            c,
            fmt::format("{} speed preset {}: {}", a2, n + 1, speed(presetSpeed, u2)),
            axis2PresetKeys.at(n),
            AXIS2,
            speedPresetsAllowed);
    }

    c = "Memory";
    b.add(c, "Previous memory slot", key::LBRACKET, NONE);
    b.add(c, "Next memory slot", key::RBRACKET, NONE);
    // The manual axes (e.g. the mill's Y and Z) are in the slots too, and
    // those in the go-to (Axis3InSlotGoTo) are wound there by hand
    const auto isManual = [&config](int n) {
        return config.read(fmt::format("Axis{}Kind", n), "none") == "manual";
    };
    const bool anyManual = isManual(3) || isManual(4);
    // (Axis 2 is left out while it's off)
    const std::string bothAxes = axis2Off ? a1 : fmt::format("{} and {}", a1, a2);
    std::string goToAxes = bothAxes;
    {
        std::vector<std::string> labels { a1 };
        if (!axis2Off) {
            labels.push_back(a2);
        }
        for (int n = 3; n <= 4; ++n) {
            if (isManual(n) && config.readBool(fmt::format("Axis{}InSlotGoTo", n), true)) {
                labels.push_back(n == 3 ? a3 : a4);
            }
        }
        if (anyManual && labels.size() > 1) {
            goToAxes.clear();
            for (std::size_t i = 0; i < labels.size(); ++i) {
                goToAxes += (i == 0 ? "" : i + 1 == labels.size() ? " and " : ", ") + labels[i];
            }
        }
    }
    b.add(
        c,
        anyManual ? "Store every axis in slot" : fmt::format("Store {} in slot", bothAxes),
        key::m,
        BOTH);
    b.add(c, fmt::format("Store {} in slot", a1), key::a1_m, AXIS1);
    b.add(c, fmt::format("Store {} in slot", a2), key::a2_m, AXIS2);
    // Going to, returning to or clearing the current slot needs something in
    // it. The commands for both axes act on each axis in turn, so they're
    // only unavailable when neither axis has anything in the slot
    const auto slotSet = [](int n) {
        return [n](const Model& m) { return m.getMemory(n, m.getCurrentMemorySlot()).has_value(); };
    };
    const auto axis1SlotSet = slotSet(1);
    const auto axis2SlotSet = slotSet(2);
    // Whether any axis has something in the slot (of those in a go-to on
    // every axis, if inGoToOnly)
    const auto anySlotSetOf = [](bool inGoToOnly) {
        return [inGoToOnly](const Model& m) {
            for (int n = 1; n <= Model::AXES; ++n) {
                if ((!inGoToOnly || m.inSlotGoTo(n)) && m.getMemory(n, m.getCurrentMemorySlot())) {
                    return true;
                }
            }
            return false;
        };
    };
    const auto eitherSlotSet = [axis1SlotSet, axis2SlotSet](const Model& m) {
        return axis1SlotSet(m) || axis2SlotSet(m);
    };
    const auto goToSlotSet = anySlotSetOf(true);
    const auto anySlotSet = anySlotSetOf(false);
    b.add(c, fmt::format("Go to slot: {}", a1), key::a1_ENTER, AXIS1, axis1SlotSet);
    b.add(c, fmt::format("Go to slot: {}", a2), key::a2_ENTER, AXIS2, axis2SlotSet);
    b.add(c, fmt::format("Go to slot: {}", goToAxes), key::aAll_ENTER, BOTH, goToSlotSet);
    // The same, but stopping where the motor's steps say (only for an axis
    // with a scale to finish on: otherwise it's no different)
    const auto hasScale = [&config](int n) {
        return config.read(fmt::format("Axis{}Scale", n), "none") != "none";
    };
    if (hasScale(1)) {
        b.add(
            c,
            fmt::format("Rough go to slot: {}", a1),
            key::a1_ShiftENTER,
            AXIS1,
            axis1SlotSet);
    }
    if (hasScale(2)) {
        b.add(
            c,
            fmt::format("Rough go to slot: {}", a2),
            key::a2_ShiftENTER,
            AXIS2,
            axis2SlotSet);
    }
    if (hasScale(1) || hasScale(2)) {
        b.add(
            c,
            // (The same axes as in the go-to above, but naming them wouldn't
            // leave room for the shortcut)
            "Rough go to slot: all",
            key::aAll_ShiftENTER,
            BOTH,
            goToSlotSet);
    }
    b.add(c, fmt::format("Fast return to slot: {}", a1), key::a1_f, AXIS1, axis1SlotSet);
    b.add(c, fmt::format("Fast return to slot: {}", a2), key::a2_f, AXIS2, axis2SlotSet);
    if (!axis2Off) {
        b.add(
            c,
            fmt::format("Fast return to slot: {} and {}", a1, a2),
            key::aAll_f,
            BOTH,
            eitherSlotSet);
    }
    b.add(c, fmt::format("Enter a {} value for slot...", a1), key::a1_i, AXIS1);
    b.add(c, fmt::format("Enter a {} value for slot...", a2), key::a2_i, AXIS2);
    b.add(c, fmt::format("Clear slot: {}", a1), key::a1_DELETE, AXIS1, axis1SlotSet);
    b.add(c, fmt::format("Clear slot: {}", a2), key::a2_DELETE, AXIS2, axis2SlotSet);
    b.add(
        c,
        anyManual ? "Clear slot: every axis" : fmt::format("Clear slot: {}", bothAxes),
        key::DELETE,
        BOTH,
        anySlotSet);
    // The clipboard, as in an editor (the whole slot, or after an axis's
    // leader, that axis alone), and undoing the last change to the slots
    const auto canCopy
        = [](int n) { return [n](const Model& m) { return m.canCopyMemorySlot(n); }; };
    const auto canPaste
        = [](int n) { return [n](const Model& m) { return m.canPasteMemorySlot(n); }; };
    b.add(c, "Copy slot", key::CtrlC, NONE, canCopy(0));
    b.add(c, "Cut slot", key::CtrlX, NONE, canCopy(0));
    b.add(c, "Paste into slot", key::CtrlV, NONE, canPaste(0));
    b.add(c, fmt::format("Copy slot: {}", a1), key::a1_CtrlC, AXIS1, canCopy(1));
    b.add(c, fmt::format("Cut slot: {}", a1), key::a1_CtrlX, AXIS1, canCopy(1));
    b.add(c, fmt::format("Paste into slot: {}", a1), key::a1_CtrlV, AXIS1, canPaste(1));
    b.add(c, fmt::format("Copy slot: {}", a2), key::a2_CtrlC, AXIS2, canCopy(2));
    b.add(c, fmt::format("Cut slot: {}", a2), key::a2_CtrlX, AXIS2, canCopy(2));
    b.add(c, fmt::format("Paste into slot: {}", a2), key::a2_CtrlV, AXIS2, canPaste(2));
    b.add(
        c, "Undo slot change", key::CtrlZ, NONE, [](const Model& m) { return m.canUndoMemory(); });
    // (A manual axis has no motor, so going to its slot shows the distance
    // to wind it)
    b.add(c, fmt::format("Store {} in slot", a3), key::a3_m, AXIS3);
    b.add(c, fmt::format("Go to slot: {} (wind it there)", a3), key::a3_ENTER, AXIS3, slotSet(3));
    b.add(c, fmt::format("Enter a {} value for slot...", a3), key::a3_i, AXIS3);
    b.add(c, fmt::format("Clear slot: {}", a3), key::a3_DELETE, AXIS3, slotSet(3));
    b.add(c, fmt::format("Copy slot: {}", a3), key::a3_CtrlC, AXIS3, canCopy(3));
    b.add(c, fmt::format("Cut slot: {}", a3), key::a3_CtrlX, AXIS3, canCopy(3));
    b.add(c, fmt::format("Paste into slot: {}", a3), key::a3_CtrlV, AXIS3, canPaste(3));
    b.add(c, fmt::format("Store {} in slot", a4), key::a4_m, AXIS4);
    b.add(c, fmt::format("Go to slot: {} (wind it there)", a4), key::a4_ENTER, AXIS4, slotSet(4));
    b.add(c, fmt::format("Enter a {} value for slot...", a4), key::a4_i, AXIS4);
    b.add(c, fmt::format("Clear slot: {}", a4), key::a4_DELETE, AXIS4, slotSet(4));
    b.add(c, fmt::format("Copy slot: {}", a4), key::a4_CtrlC, AXIS4, canCopy(4));
    b.add(c, fmt::format("Cut slot: {}", a4), key::a4_CtrlX, AXIS4, canCopy(4));
    b.add(c, fmt::format("Paste into slot: {}", a4), key::a4_CtrlV, AXIS4, canPaste(4));

    c = "Position";
    b.add(c, fmt::format("Zero {}", a1), key::a1_z, AXIS1);
    b.add(c, fmt::format("Zero {}", a2), key::a2_z, AXIS2);
    // (With manual axes, it zeroes them too)
    const bool manualAxes = config.read("Axis3Kind", "none") == "manual"
        || config.read("Axis4Kind", "none") == "manual";
    b.add(
        c, manualAxes ? "Zero all axes" : fmt::format("Zero {}", bothAxes), key::aAll_z, BOTH);
    b.add(c, fmt::format("Set {} position...", a1), key::a1_s, AXIS1);
    b.add(c, fmt::format("Set {} position (or diameter)...", a2), key::a2_s, AXIS2);
    b.add(c, fmt::format("Go to {} position...", a1), key::a1_g, AXIS1);
    b.add(c, fmt::format("Go to {} position...", a2), key::a2_g, AXIS2);
    b.add(c, fmt::format("Move {} by an offset...", a1), key::a1_r, AXIS1);
    b.add(c, fmt::format("Move {} by an offset...", a2), key::a2_r, AXIS2);
    b.add(c, fmt::format("Repeat offset move: {}", a1), key::a1_FULLSTOP, AXIS1);
    b.add(c, fmt::format("Repeat offset move: {}", a2), key::a2_FULLSTOP, AXIS2);
    if (!axis2Off) {
        b.add(c, fmt::format("Repeat offset move: {} and {}", a1, a2), key::aAll_FULLSTOP, BOTH);
    }
    b.add(c, fmt::format("Halve {} (to find a centre)", a1), key::a1_h, AXIS1);
    // (Only with a scale on the axis)
    if (config.read("Axis1Scale", "none") != "none") {
        b.add(
            c, fmt::format("Re-base {} from its scale", a1), key::a1_b, AXIS1, [](const Model& m) {
                return m.canRebaseFromScale(1);
            });
    }
    b.add(c, fmt::format("Halve {} (to find a centre)", a2), key::a2_h, AXIS2);
    if (config.read("Axis2Scale", "none") != "none") {
        b.add(
            c, fmt::format("Re-base {} from its scale", a2), key::a2_b, AXIS2, [](const Model& m) {
                return m.canRebaseFromScale(2);
            });
    }
    // The manual axes (e.g. the mill's Y and Z), which are moved by hand
    b.add(c, fmt::format("Zero {}", a3), key::a3_z, AXIS3);
    b.add(c, fmt::format("Set {} position...", a3), key::a3_s, AXIS3);
    b.add(c, fmt::format("Go to {} position by hand...", a3), key::a3_g, AXIS3);
    b.add(c, fmt::format("Halve {} (to find a centre)", a3), key::a3_h, AXIS3);
    b.add(c, fmt::format("Zero {}", a4), key::a4_z, AXIS4);
    b.add(c, fmt::format("Set {} position...", a4), key::a4_s, AXIS4);
    b.add(c, fmt::format("Go to {} position by hand...", a4), key::a4_g, AXIS4);
    b.add(c, fmt::format("Halve {} (to find a centre)", a4), key::a4_h, AXIS4);
    b.add(c, fmt::format("Previous position: {}", a1), key::a1_l, AXIS1);
    b.add(c, fmt::format("Previous position: {}", a2), key::a2_l, AXIS2);
    if (!axis2Off) {
        b.add(c, fmt::format("Previous position: {} and {}", a1, a2), key::aAll_l, BOTH);
    }
    b.add(c, fmt::format("Retract / unretract {}", a2), key::r, AXIS2);

    // (The controller requires axis 2 for these modes)
    // (Most have no shortcut, so are chosen here, by their hotkeys)
    c = "Modes";
    b.add(c, "Threading...", key::threadingMode, BOTH, nullptr, 't');
    b.add(c, "Taper...", key::taperMode, BOTH, nullptr, 'p');
    b.add(c, "Quick chamfer (45 deg taper)", key::h, BOTH, nullptr, 'h');
    // (Only with the current feature, from which they're cut)
    if (config.readBool("CurrentFeature", false)) {
        b.add(c, "Radius on the end...", key::radiusEndMode, BOTH, nullptr, 'o');
        b.add(
            c, "Filleted shoulder (experimental)...", key::radiusShoulderMode, BOTH, nullptr, 'f');
    }
    b.add(c, "Multi-pass (experimental)...", key::multiPassMode, BOTH, nullptr, 'm');
    b.add(
        c,
        "Threading passes...",
        key::threadingPasses,
        BOTH,
        [](const Model& m) { return m.getMode() == Mode::Threading; },
        'n');
    b.add(c, "Cut knurling (experimental)...", key::knurlingMode, BOTH, nullptr, 'k');
    // (Only on a machine with a rotary table as axis 2, e.g. the mill)
    if (config.readBool("GearCutting", false)) {
        b.add(c, "Gear cutting...", key::gearCuttingMode, BOTH, nullptr, 'c');
    }
    // (Only on a machine with X, and Y as a manual axis, e.g. the mill)
    if (config.readBool("BoltHoles", false)) {
        const auto boltHoles = [](const Model& m) { return m.boltHolesSet(); };
        b.add(c, "Bolt holes...", key::boltHoleMode, AXIS1 | AXIS3, nullptr, 'b');
        b.add(c, "Next bolt hole", key::n, AXIS1 | AXIS3, boltHoles);
        b.add(c, "Previous bolt hole", key::p, AXIS1 | AXIS3, boltHoles);
    }
    // (Rarely changed, so no shortcut. It moves nothing, so can be changed
    // at any time.) Worded as a statement of how it's set now ("is ON"),
    // which can't be mistaken for what choosing it does, as "Turn
    // auto-retract off" could be. A toggles it and the menu stays open, so
    // the new wording shows which way it's now set; Enter closes the menu.
    // The threading display shows it too
    b.add(
        c,
        fmt::format("Auto-retract is {} (threading)", threadingAutoRetract ? "ON" : "OFF"),
        key::toggleThreadingAutoRetract,
        BOTH,
        nullptr,
        'a',
        true);
    b.add(
        c,
        "Go / pause the passes",
        key::ENTER,
        BOTH,
        [](const Model& m) {
            return m.getMode() == Mode::MultiPass
                || (m.getMode() == Mode::Threading && m.threadingPassesSet())
                || m.getMode() == Mode::Knurling || m.gearCuttingSet() || m.radiusSet();
        },
        'g');
    if (!axis2Off) {
        b.add(
            c,
            fmt::format("{} retraction direction...", a2),
            key::retractionSetup,
            BOTH,
            nullptr,
            'r');
    }
    b.add(c, "Exit mode", key::ESC, NONE, nullptr, 'x');

    // The hotkeys are the axes' names (e.g. z and x on the lathe)
    const auto axisHotkey = [](const std::string& label) -> char {
        if (!label.empty() && std::isalpha(static_cast<unsigned char>(label.front()))) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(label.front())));
        }
        return 0;
    };
    const char a1Hotkey = axisHotkey(a1);
    const char a2Hotkey = axisHotkey(a2);
    if (config.readBool("CurrentFeature", false)) {
        c = "Feature";
        b.add(c, fmt::format("Mark the work's end ({} here)", a1), key::a1_e, BOTH, nullptr, 'e');
        b.add(
            c,
            "Record the diameter here",
            key::a2_d,
            BOTH,
            [](const Model& m) { return m.getDiameterMm().has_value(); },
            'd');
        const auto goTo = [](bool diameter, bool workEnd) {
            return [diameter, workEnd](const Model& m) {
                return m.featureGoToAllowed() && (!diameter || m.getFeatureDiameterMm())
                    && (!workEnd || m.getWorkEndZ());
            };
        };
        b.add(
            c,
            "Go to its start (clear of the end)",
            key::featureStart,
            BOTH,
            goTo(true, true),
            'g');
        b.add(
            c,
            "Go to its start (at the end exactly)",
            key::featureStartExact,
            BOTH,
            goTo(true, true),
            'h');
        b.add(
            c, fmt::format("{} to its Ø", a2), key::featureDiameter, BOTH, goTo(true, false), 'x');
        b.add(
            c,
            fmt::format("{} to the work's end (clear of it)", a1),
            key::featureEnd,
            BOTH,
            goTo(false, true),
            'z');
        b.add(
            c,
            fmt::format("{} to the work's end (exactly)", a1),
            key::featureEndExact,
            BOTH,
            goTo(false, true),
            'w');
        b.add(
            c,
            "Clear the feature",
            key::clearFeature,
            BOTH,
            [](const Model& m) {
                return m.getFeatureDiameterMm().has_value() || m.getWorkEndZ().has_value();
            },
            'c');
    }

    // (Only on a lathe, with ToolLibrary in the config)
    if (config.readBool("ToolLibrary", false)) {
        c = "Tool library";
        const auto canChange = [](const Model& m) { return m.toolChangeUnavailable().empty(); };
        const auto measuring = [](const Model& m) { return m.isMeasuringTool(); };
        b.add(c, "Change tool...", key::t, BOTH, canChange, 'c');
        b.add(c, "Define a new tool (measure it)...", key::toolNew, BOTH, canChange, 'n');
        b.add(
            c,
            "Measure a tool again...",
            key::toolMeasureAgain,
            BOTH,
            [](const Model& m) {
                return m.toolChangeUnavailable().empty() && m.toolLibrary().tools().size() > 1;
            },
            'm');
        b.add(
            c,
            "Describe the current tool...",
            key::toolEdit,
            BOTH,
            [](const Model& m) { return !m.isMeasuringTool() && m.toolLibrary().currentIsKnown(); },
            'd');
        b.add(c, "Record the touch (Enter)", key::toolTouch, BOTH, measuring, 'r');
        b.add(c, "Cancel measuring (Esc)", key::toolCancelMeasuring, BOTH, measuring, 'a');
    }

    c = "Axis locks";
    b.add(c, fmt::format("Lock / unlock {}", a1), key::a1_k, AXIS1, nullptr, a1Hotkey);
    b.add(
        c,
        fmt::format("Lock / unlock {}", a2),
        key::a2_k,
        AXIS2,
        nullptr,
        a2Hotkey != a1Hotkey ? a2Hotkey : 0);

    c = "System";
    b.add(c, imperial ? "Show mm" : "Show inches", key::u, NONE, nullptr, 'u');
    b.add(c, "Quit", key::CtrlQ, NONE, nullptr, 'q');
    // In mock builds (FAKE) this is shown, so the menu looks the same as on
    // the Pi, but greyed out: shutting down isn't done in mock builds
#ifdef FAKE
    const auto shutdownAvailable = [](const Model&) { return false; };
#else
    const auto shutdownAvailable = [](const Model&) { return true; };
#endif
    b.add(c, "Shut down the computer", key::ASTERISK, NONE, shutdownAvailable, 'd');
    b.add(
        c,
        "Clear the limit switch stop",
        key::clearLimitTrip,
        NONE,
        [](const Model& m) { return m.limitSwitchTripped(); },
        'l');
    // Turning axis 2 off while it isn't used, e.g. the mill's rotary table
    // (worded as the other toggles are)
    if (Model::axisCanTurnOff(config, 2)) {
        b.add(
            c,
            fmt::format("{} axis is {}", a2, axis2Off ? "OFF" : "ON"),
            key::toggleAxis2Off,
            NONE,
            nullptr,
            'a',
            true);
    }
    // Freeing an axis to turn it by hand (only with an enable pin and a
    // scale: see Model::axisHold()). The same key holds it again
    const auto freeable = [&config](int n) {
        return !config.read(fmt::format("Axis{}GpioEnablePin", n), "").empty()
            && config.read(fmt::format("Axis{}Scale", n), "none") != "none";
    };
    const auto canToggleFree = [](int n) {
        return [n](const Model& m) {
            return m.axisHold(n) == Model::AxisHold::Free
                || (m.canFreeAxis(n) && m.freeAxisRefusal(n).empty());
        };
    };
    if (freeable(1)) {
        b.add(
            c,
            fmt::format("Free {} to turn, or hold it", a1),
            key::a1_F6,
            AXIS1,
            canToggleFree(1),
            'h');
    }
    if (freeable(2)) {
        b.add(
            c,
            fmt::format("Free {} to turn, or hold it", a2),
            key::a2_F6,
            AXIS2,
            canToggleFree(2),
            'j');
    }
    // (Only with a scale on axis 1)
    if (config.read("Axis1Scale", "none") != "none") {
        // (Worded, and toggled, as threading's auto-retract is)
        b.add(
            c,
            fmt::format("Finishing on the scale is {} ({})", axis1FinishOnScale ? "ON" : "OFF", a1),
            key::toggleAxis1FinishOnScale,
            AXIS1,
            nullptr,
            'f',
            true);
        b.add(
            c,
            fmt::format("Measure {}'s backlash (with its scale)", a1),
            key::measureAxis1Backlash,
            AXIS1,
            [](const Model& m) { return m.canMeasureAxis1Backlash(); },
            'b');
        b.add(
            c,
            fmt::format("Finish measuring {}'s backlash", a1),
            key::finishAxis1Backlash,
            AXIS1,
            [](const Model& m) {
                return m.axis1BacklashSurvey() && !m.axis1BacklashSurvey()->empty()
                    && !m.isMeasuringBacklash();
            },
            'n');
    }
    // (Only with a scale on axis 2)
    if (config.read("Axis2Scale", "none") != "none") {
        b.add(
            c,
            fmt::format("Finishing on the scale is {} ({})", axis2FinishOnScale ? "ON" : "OFF", a2),
            key::toggleAxis2FinishOnScale,
            AXIS2,
            nullptr,
            'g',
            true);
    }

    return b.take();
}

} // namespace mgo
