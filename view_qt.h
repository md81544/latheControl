#pragma once

#include "iview.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace mgo {

class Model;

// Qt implementation of the view. Qt types are kept out of this header (they
// live in the implementation, view_qt.cpp), so the rest of the program doesn't
// depend on Qt.
//
// Note a QApplication must exist before this is initialised. The controller
// runs on Qt's event loop (runEventLoop()), with a timer calling it to update.
// Dialogs don't block: they're window modal, and call back when closed.
class ViewQt final : public IView {
public:
    ViewQt();
    ~ViewQt() override;
    void initialise(const Model&) override;
    void close() override;
    void runEventLoop(std::chrono::milliseconds interval, std::function<void()> tick) override;
    void quitEventLoop() override;
    int getEvents() override;
    std::optional<double> gamepadRapidAmount() const override;
    void openInput(
        Input::Type type,
        std::string_view prompt,
        std::vector<std::string> additionalText,
        std::function<void(const Input::Return&)> onDone,
        std::string_view defaultEntry = "",
        std::optional<std::vector<std::string>> listItems = std::nullopt,
        calc::Context calculator = {}) override;
    void openTaperDialog(double currentAngle, std::function<void(std::optional<double>)> onDone)
        override;
    void openThreadDialog(
        const ThreadTable& threads,
        ThreadChoice current,
        std::function<void(std::optional<ThreadChoice>)> onDone) override;
    void openMultiPassDialog(
        const MultiPassDialogInfo& info,
        std::function<void(std::optional<MultiPassSetup>)> onDone) override;
    void openGearDialog(
        const GearDialogInfo& info,
        std::function<void(std::optional<GearSetup>)> onDone) override;
    void openRadiusDialog(
        const RadiusDialogInfo& info,
        std::function<void(std::optional<RadiusSetup>)> onDone) override;
    void openBoltHoleDialog(
        const BoltHoleDialogInfo& info,
        std::function<void(std::optional<BoltHoleSetup>)> onDone) override;
    bool isDialogOpen() const override;
    void cancelDialog() override;
    void updateDisplay(const Model&) override;
    void setMenu(const Menu* menu) override;

    // Whether a menu row (a command's description, with its hotkey added in
    // brackets if it isn't in the description, and its shortcut on the right)
    // fits across the menu without the two overlapping. For the tests, as the
    // font is only known once initialised
    bool
    menuRowFits(const std::string& description, char hotkey, const std::string& shortcut) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

// Where to put items along a line (e.g. the status line), left to right. Each
// goes at its usual x, unless the one before it would reach into it, when it's
// moved along to leave gap after that one. Given each item's usual x and its
// width, in order; returns each one's x
std::vector<float> lineUpItems(const std::vector<std::pair<float, float>>& items, float gap);

// How long a move has to go, short enough for the status line: "45s",
// "1m45s" or "1h05m" (see Model::axisSecondsToGo())
std::string formatTimeToGo(double seconds);

// While a multi-pass waits for axis 1's scale to settle before a cut (see
// IMultiPassMachine::cutReady()), the lines of the overlay shown over the
// display, so it's clear why keys do nothing meanwhile; otherwise empty
std::vector<std::string> settlingOverlayText(const Model& model);

} // namespace mgo
