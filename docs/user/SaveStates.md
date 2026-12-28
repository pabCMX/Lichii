# User Handbook - Save States

A save state records a running game at a specific moment. Load the state to return to that moment, even after you close and restart the game. Each game has five slots. Save states are separate from the game's own saves.

## Save and load

Start the game and make sure it is running. If the game is paused, resume it first. Open **Emulation** in the menu bar or the title bar and select a slot.

| Menu | Default keys | Action |
| --- | --- | --- |
| **Save State > Slot 1** to **Slot 5** | Shift+F1 to Shift+F5 | Save to the selected slot. This replaces any state in that slot. |
| **Load State > Slot 1** to **Slot 5** | F1 to F5 | Return to the state in the selected slot. |

Both menus show the date and time of each save in your system's format, or mark the slot as empty. If you load an empty slot, the game continues and you see a message such as "Slot 2 is empty".

You can change the keys in **Configure > Hotkeys**. Look for **Load State Slot 1** through **Load State Slot 5** and **Save State Slot 1** through **Save State Slot 5**. These actions have no default controller buttons.

The following shortcuts changed to free F1 to F5.

| Action | Old default | New default |
| --- | --- | --- |
| Load/Remove Amiibo | F2 | Ctrl+F2 |
| Continue/Pause Emulation | F4 | F7 |
| Stop Emulation | F5 | Shift+F6 |

Lichii updates older profiles once and keeps your custom shortcuts. If another action already uses a new default, the old shortcut stays in place and the conflicting slot action gets no shortcut. The log lists each change.

## What you see

- The game stops briefly while Lichii saves or loads. The window stays responsive. Other slot actions are unavailable until the operation ends.
- A message at the top of the game window shows the slot, progress from 0 to 100%, and the result. In fullscreen, this is the only message you see.
- The status bar shows how long the operation took and, for a save, how much data Lichii wrote. If the operation fails, check the status bar and the log for details. **View > Quick controls > Session status** shows the last message.
- If you pause, stop or close the game during a save or load, Lichii finishes the operation first.

## Limits

Use the same Lichii build and game version that you used to save the state. Lichii checks its own build and the game's main executable ID when available. It cannot detect every update, mod or change to external files. If you saved during gameplay, wait until gameplay starts before you load the state.

- Save states require the Vulkan renderer and multicore CPU emulation.
- The slots are shared by all user profiles. If a state uses another save folder than the running game, Lichii asks before it loads the state. If you load it, the game can overwrite the saves of the current profile.
- Lichii cannot save while the video decoder or the hardware audio decoder is active, while the game uses a Joy-Con 2 as a mouse, or while a network socket is active or configured.
- After a load, some visual effects, such as light flares, can look wrong for a few frames.
- A load does not restore the sound held in effects such as echo and reverb. Lichii does not restore Opus decoder history. You may hear a brief gap or click in voices or music.

## If Lichii refuses a save or load

The game continues. A refused save leaves the slot unchanged.

| Reason | What you can do |
| --- | --- |
| The game could not be stopped in time | Try again. |
| The state does not match the running game | Load during gameplay with the same Lichii build and game version, or save a new state. |
| Try again later | Check the status bar for the cause. Wait until the activity ends, then try again. |
| Save states work only with the Vulkan renderer | In **Configure > Graphics**, set **Graphics API** to **Vulkan**. |
| Save states need multicore CPU emulation | In **Configure > System**, go to **Core** and enable **Multicore CPU emulation**. |
| Another Lichii instance is using this slot | Wait for the other instance to finish, then try again. |
| Not enough disk space | Free at least 5 GiB on the drive that holds the slot. |
| A state file could not be written or read | Check the folder permissions and free disk space. |

For details, search the log for the slot number, for example `Save state save of slot 2:` or `Save state load of slot 2:`.

## If a load fails part way

If you see "the load failed part way and the game stays stopped", **stop the game and start it again**. The load changed part of the running game before it failed. Resuming, saving or loading again can cause a crash.

## Disk space and files

A state can take several GiB. A save needs at least **5 GiB free**, even when you overwrite a slot. Lichii keeps the previous state until the new one is complete.

All slots for a game share memory pages in the `#store` folder. Lichii skips pages filled with zeros and writes each distinct page only once. After a save, Lichii removes pages that no slot uses. Close the game in all instances before moving or replacing any state files.

If a pack is missing or too short, Lichii refuses to load or reuse the missing pages. If a pack has no recorded modification time or its time changed, Lichii checks the affected pages before it uses them. Other slots can still load and save. To recover, close Lichii and restore the entire save state folder for that game from a matching backup.

Slot folders are under `savestate/slots/<program id>/slot-N` in the Lichii cache.

| Installation | Cache folder |
| --- | --- |
| Windows | `%APPDATA%\lichii\cache` |
| Linux | `~/.cache/lichii` |
| Portable | `user/cache` next to Lichii |

Two Lichii instances running the same game share these folders. A lock allows only one instance at a time to use a given slot or the shared store.

- To move a game's states to another PC, copy the entire `slots/<program id>` folder, including `#store`. A slot folder alone is incomplete. Load only states you trust.
- To delete all states for a game, close the game in all instances of Lichii and delete its `slots/<program id>` folder.
