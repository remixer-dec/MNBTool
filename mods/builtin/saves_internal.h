#pragma once

// Between the parts of the Saves mod (saves.cpp, saves_writer.cpp).
namespace builtin::saves {

// save_current_game runs through this mod's hook with the remove/rename transaction.
bool save_transaction_ready();
// On this thread: a save of this mod's hook is under way; a write of it failed.
bool save_in_progress();
void fail_current_save();
bool current_save_failed();

// The block writer and verifier of the save body; after packaged mods started.
void link_writer(const char* owner);

}  // namespace builtin::saves
