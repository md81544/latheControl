#pragma once

namespace mgo {

namespace key {

// This is not meant to be exhaustive

constexpr int None = -1;

constexpr int EQUALS = 61;
constexpr int MINUS = 45;
constexpr int BACKSLASH = 92;
constexpr int PIPE = 124;
constexpr int ENTER = 10;
constexpr int UP = 259;
constexpr int DOWN = 258;
constexpr int LEFT = 260;
constexpr int RIGHT = 261;
constexpr int COMMA = 44;
constexpr int FULLSTOP = 46;
constexpr int LBRACKET = 91; // [
constexpr int RBRACKET = 93; // ]
constexpr int ASTERISK = 42;
constexpr int ESC = 27;
constexpr int BACKSPACE = 8;
constexpr int TAB = 9; // opens / closes the menu
constexpr int DELETE = 127;
constexpr int SPACE = 32;
constexpr int COLON = 58;

constexpr int F1 = 265;
constexpr int F2 = 266;
constexpr int F3 = 267;
constexpr int F4 = 268;
constexpr int F5 = 269;
constexpr int F6 = 270;
constexpr int F7 = 271;
constexpr int F8 = 272;
constexpr int F9 = 273;
constexpr int F10 = 274;
constexpr int F11 = 275;
constexpr int F12 = 276;

constexpr int ZERO = 48;
constexpr int ONE = 49;
constexpr int TWO = 50;
constexpr int THREE = 51;
constexpr int FOUR = 52;
constexpr int FIVE = 53;
constexpr int SIX = 54;
constexpr int SEVEN = 55;
constexpr int EIGHT = 56;
constexpr int NINE = 57;

constexpr int A = 65;
constexpr int B = 66;
constexpr int C = 67;
constexpr int D = 68;
constexpr int E = 69;
constexpr int F = 70;
constexpr int G = 71;
constexpr int H = 72;
constexpr int I = 73;
constexpr int J = 74;
constexpr int K = 75;
constexpr int L = 76;
constexpr int M = 77;
constexpr int N = 78;
constexpr int O = 79;
constexpr int P = 80;
constexpr int Q = 81;
constexpr int R = 82;
constexpr int S = 83;
constexpr int T = 84;
constexpr int U = 85;
constexpr int V = 86;
constexpr int W = 87;
constexpr int X = 88;
constexpr int Y = 89;
constexpr int Z = 90;

constexpr int a = 97;
constexpr int b = 98;
constexpr int c = 99;
constexpr int d = 100;
constexpr int e = 101;
constexpr int f = 102;
constexpr int g = 103;
constexpr int h = 104;
constexpr int i = 105;
constexpr int j = 106;
constexpr int k = 107;
constexpr int l = 108;
constexpr int m = 109;
constexpr int n = 110;
constexpr int o = 111;
constexpr int p = 112;
constexpr int q = 113;
constexpr int r = 114;
constexpr int s = 115;
constexpr int t = 116;
constexpr int u = 117;
constexpr int v = 118;
constexpr int w = 119;
constexpr int x = 120;
constexpr int y = 121;
constexpr int z = 122;

// Axis 1 leader-prefixed keys ( 0x1000 = bit 12 is set )
constexpr int a1_z = z + 0x1000; // axis1 zero
constexpr int a1_m = m + 0x1000; // axis1 memorise
constexpr int a1_g = g + 0x1000; // axis1 go to number
constexpr int a1_r = r + 0x1000; // axis1 go to relative offset
constexpr int a1_s = s + 0x1000; // axis1 manual set
constexpr int a1_f = f + 0x1000; // fast return on axis 1
constexpr int a1_i = i + 0x1000; // input memory on axis 1
constexpr int a1_k = k + 0x1000; // lock axis 1
constexpr int a1_l = l + 0x1000; // last position for axis 1
constexpr int a1_1 = ONE + 0x1000; // axis1 speed 1
constexpr int a1_2 = TWO + 0x1000; // axis1 speed 2
constexpr int a1_3 = THREE + 0x1000; // axis1 speed 3
constexpr int a1_4 = FOUR + 0x1000; // axis1 speed 4
constexpr int a1_5 = FIVE + 0x1000; // axis1 speed 5
constexpr int a1_ENTER = ENTER + 0x1000; // axis1 return to memory
constexpr int a1_MINUS = MINUS + 0x1000; // axis1 speed decrease
constexpr int a1_EQUALS = EQUALS + 0x1000; // axis1 speed increase
constexpr int a1_FULLSTOP = '.' + 0x1000;
constexpr int a1_DELETE = key::DELETE + 0x1000;
constexpr int a1_e = e + 0x1000; // mark the work's end (current feature)
constexpr int a1_h = h + 0x1000; // halve axis 1's position (to find a centre)
constexpr int a1_b = b + 0x1000; // re-base axis 1 from its scale
constexpr int a1_F6 = F6 + 0x1000; // free axis 1's motor (to turn by hand), or hold it again

// Axis 2 leader-prefixed keys ( 0x2000 = bit 13 is set )
constexpr int a2_z = z + 0x2000; // axis2 zero
constexpr int a2_m = m + 0x2000; // axis2 memorise
constexpr int a2_g = g + 0x2000; // axis2 go to number
constexpr int a2_r = r + 0x2000; // axis2 go to relative offset
constexpr int a2_s = s + 0x2000; // axis2 manual set
constexpr int a2_f = f + 0x2000; // fast return on axis 2
constexpr int a2_i = i + 0x2000; // input memory for axis 2
constexpr int a2_k = k + 0x2000; // lock acis 2
constexpr int a2_l = l + 0x2000; // last position on axis 2
constexpr int a2_1 = ONE + 0x2000; // axis2 speed 1
constexpr int a2_2 = TWO + 0x2000; // axis2 speed 2
constexpr int a2_3 = THREE + 0x2000; // axis2 speed 3
constexpr int a2_4 = FOUR + 0x2000; // axis2 speed 4
constexpr int a2_5 = FIVE + 0x2000; // axis2 speed 5
constexpr int a2_ENTER = ENTER + 0x2000; // axis2 return to memory
constexpr int a2_MINUS = MINUS + 0x2000; // axis2 speed decrease
constexpr int a2_EQUALS = EQUALS + 0x2000; // axis2 speed increase
constexpr int a2_FULLSTOP = '.' + 0x2000;
constexpr int a2_DELETE = key::DELETE + 0x2000;
constexpr int a2_d = d + 0x2000; // record the feature's diameter (current feature)
constexpr int a2_h = h + 0x2000; // halve axis 2's position (to find a centre)
constexpr int a2_b = b + 0x2000; // re-base axis 2 from its scale
constexpr int a2_F6 = F6 + 0x2000; // free axis 2's motor (to turn by hand), or hold it again

// Axis All leader-prefixed keys ( 0x4000 = bit 14 is set )
constexpr int aAll_z = z + 0x4000; // All axis zero
constexpr int aAll_ENTER = ENTER + 0x4000; // All axis zero
constexpr int aAll_f = f + 0x4000;
constexpr int aAll_l = l + 0x4000; // last position on both axes
constexpr int aAll_FULLSTOP = '.' + 0x4000;
constexpr int aAll_DELETE = key::DELETE + 0x4000;

// Axis 3 and 4 leader-prefixed keys: the manual axes (e.g. the mill's Y and
// Z). 0x8000 = bit 15 is set for axis 3, and 0x20000 = bit 17 for axis 4
// (bit 16 is Ctrl)
constexpr int a3_z = z + 0x8000; // zero axis 3
constexpr int a3_s = s + 0x8000; // set axis 3's position
constexpr int a3_h = h + 0x8000; // halve axis 3's position (to find a centre)
constexpr int a4_z = z + 0x20000; // zero axis 4
constexpr int a4_s = s + 0x20000; // set axis 4's position
constexpr int a4_h = h + 0x20000; // halve axis 4's position (to find a centre)
constexpr int a3_m = m + 0x8000; // store axis 3 in the memory slot
constexpr int a4_m = m + 0x20000; // store axis 4 in the memory slot
constexpr int a3_ENTER = ENTER + 0x8000; // go to axis 3's memory slot (by hand)
constexpr int a4_ENTER = ENTER + 0x20000; // go to axis 4's memory slot (by hand)
constexpr int a3_g = g + 0x8000; // go to a position on axis 3 (by hand)
constexpr int a4_g = g + 0x20000; // go to a position on axis 4 (by hand)
constexpr int a3_DELETE = key::DELETE + 0x8000; // clear axis 3's memory slot
constexpr int a4_DELETE = key::DELETE + 0x20000; // clear axis 4's memory slot
constexpr int a3_i = i + 0x8000; // input a value for axis 3's memory slot
constexpr int a4_i = i + 0x20000; // input a value for axis 4's memory slot

// The axis a leader-prefixed key is for (1 to 4), or 0 if it isn't one (or
// it's for every axis)
constexpr int axisOfKey(int keyCode)
{
    if (keyCode & 0x20000) {
        return 4;
    }
    if (keyCode & 0x8000) {
        return 3;
    }
    if (keyCode & 0x4000) {
        return 0;
    }
    if (keyCode & 0x2000) {
        return 2;
    }
    if (keyCode & 0x1000) {
        return 1;
    }
    return 0;
}

// Commands with no shortcut of their own, chosen from the menu (the modes
// were once reached with the F2 leader key, which has gone)
constexpr int threadingMode = 7002; // threading mode
constexpr int taperMode = 7003; // taper mode
constexpr int retractionSetup = 7004; // axis 2 (X) retraction direction
constexpr int radiusEndMode = 7005; // radius mode (a radius on the work's end)
constexpr int multiPassMode = 7007; // multi-pass mode
constexpr int clearFeature = 7008; // clear the current feature
constexpr int featureStart = 7009; // go to the feature's start, clear of the end
constexpr int featureStartExact = 7010; // go to the feature's start, at the end exactly
constexpr int featureDiameter = 7011; // X to the feature's diameter
constexpr int featureEnd = 7012; // Z to the work's end, clear of it
constexpr int featureEndExact = 7013; // Z to the work's end exactly
constexpr int threadingPasses = 7014; // threading passes (a multi-pass, in threading mode)
constexpr int clearLimitTrip = 7015; // clear a limit switch's stop
constexpr int toggleThreadingAutoRetract = 7016; // threading: auto-retract on / off
constexpr int knurlingMode = 7017; // cut knurling mode
constexpr int gearCuttingMode = 7018; // gear cutting mode
constexpr int measureAxis1Backlash = 7019; // measure axis 1's backlash with its scale
constexpr int toggleAxis1FinishOnScale = 7020; // finish axis 1's moves on its scale: on / off
constexpr int radiusShoulderMode = 7021; // radius mode (a shoulder with a fillet)
constexpr int toolNew = 7022; // tool library: define a new tool (measuring it)
constexpr int toolMeasureAgain = 7023; // tool library: measure a tool again
constexpr int toolTouch = 7024; // tool library: record a touch, while measuring (Enter)
constexpr int toolCancelMeasuring = 7025; // tool library: cancel measuring (Esc)
constexpr int toggleAxis2FinishOnScale = 7027; // finish axis 2's moves on its scale: on / off
constexpr int toolEdit = 7026; // tool library: the current tool's description and nose radius
constexpr int boltHoleMode = 7028; // bolt hole mode (mill)
// Choose axis 1's backlash compensation from its measurements
constexpr int finishAxis1Backlash = 7029;
constexpr int toggleAxis2Off = 7030; // axis 2 (e.g. the mill's rotary table): on / off

// Joystick specific "keys"
// Note some joystick commands just return regular keycodes.
constexpr int js_left = 8000;
constexpr int js_right = 8001;
constexpr int js_up = 8002;
constexpr int js_down = 8003;
constexpr int js_rapid_left = 8004;
constexpr int js_rapid_right = 8005;
constexpr int js_rapid_up = 8006;
constexpr int js_rapid_down = 8007;

// Sent (by the view, and the gamepad) when a rapid's key or stick is let
// go. The controller slows the rapid down to a stop if it can (see
// Model::rapidReleased()), and otherwise treats it as Space
constexpr int RAPID_RELEASED = 8008;

// Random others
constexpr int CTRL = 0x10000;
constexpr int ALT = 0x100000;
// Set (by the view) on key codes which came from the gamepad rather than the
// keyboard. Only the menu cares (the D-pad's w/a/s/d navigate it, and pad
// buttons are never menu hotkeys); the controller removes it before acting on
// a key
constexpr int JOYSTICK = 0x200000;
// Shift, for the keys which don't have a code of their own with it (letters
// do: key::A)
constexpr int SHIFT = 0x400000;

constexpr int CtrlQ = key::q | CTRL; // quit
// The memory slots' clipboard, as in an editor: copy, cut and paste the
// current slot, and undo the last change to the slots. After an axis's leader
// key (the leader's bit added, as for any key), copy, cut and paste are for
// that axis alone; after \, for every axis, as without a leader
constexpr int CtrlC = key::c | CTRL;
constexpr int CtrlX = key::x | CTRL;
constexpr int CtrlV = key::v | CTRL;
constexpr int CtrlZ = key::z | CTRL;
constexpr int a1_CtrlC = CtrlC + 0x1000;
constexpr int a1_CtrlX = CtrlX + 0x1000;
constexpr int a1_CtrlV = CtrlV + 0x1000;
constexpr int a2_CtrlC = CtrlC + 0x2000;
constexpr int a2_CtrlX = CtrlX + 0x2000;
constexpr int a2_CtrlV = CtrlV + 0x2000;
constexpr int aAll_CtrlC = CtrlC + 0x4000;
constexpr int aAll_CtrlX = CtrlX + 0x4000;
constexpr int aAll_CtrlV = CtrlV + 0x4000;
constexpr int a3_CtrlC = CtrlC + 0x8000;
constexpr int a3_CtrlX = CtrlX + 0x8000;
constexpr int a3_CtrlV = CtrlV + 0x8000;
constexpr int a4_CtrlC = CtrlC + 0x20000;
constexpr int a4_CtrlX = CtrlX + 0x20000;
constexpr int a4_CtrlV = CtrlV + 0x20000;
// Go to the current memory slot as Enter does, but without finishing on the
// scale. (Wherever Enter does something else, Shift+Enter does the same)
constexpr int ShiftENTER = key::ENTER | SHIFT;
constexpr int a1_ShiftENTER = ShiftENTER + 0x1000;
constexpr int a2_ShiftENTER = ShiftENTER + 0x2000;
constexpr int aAll_ShiftENTER = ShiftENTER + 0x4000;
constexpr int AltW = key::w | ALT; // big nudge
constexpr int AltA = key::a | ALT; // big nudge
constexpr int AltS = key::s | ALT; // big nudge
constexpr int AltD = key::d | ALT; // big nudge
constexpr int AltLeft = key::LEFT | ALT; // rapid
constexpr int AltRight = key::RIGHT | ALT; // rapid
constexpr int AltUp = key::UP | ALT; // rapid
constexpr int AltDown = key::DOWN | ALT; // rapid

} // namespace key
} // namespace mgo
