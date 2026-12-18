#pragma once

// Saves (builtin.saves) for other built-ins. Without the mod running, each call
// leaves the game's own saving as it is.
namespace builtin::saves {

// Whether a town or scripted autosave may run now: false while the minimum time
// between them (setting "autosave-interval") holds. True without the mod.
bool autosave_due();

// Held around the auto_save script operation's save (Script Operations): the
// save is a timed autosave and, with autosave slots on, goes to the autosave
// slot. Without the mod the save is the stock one, to the current slot.
class ScriptedAutosave {
public:
    ScriptedAutosave();
    ~ScriptedAutosave();
    ScriptedAutosave(const ScriptedAutosave&) = delete;
    ScriptedAutosave& operator=(const ScriptedAutosave&) = delete;
};

}  // namespace builtin::saves
