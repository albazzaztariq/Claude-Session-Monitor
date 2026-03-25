# Claude Session Monitor — Handoff Document

## What It Is
A native Win32 C application that sits on the Windows taskbar and monitors active Claude Code sessions in real-time. Shows each session's name and current activity (Bash, Coding, Reading, Idle, etc.). Flashes the taskbar button when a session goes idle (finished work). Think of it as a micro-SCADA panel for Claude Code instances.

## Repo
https://github.com/albazzaztariq/Claude-Session-Monitor

## Project Structure
```
Claude Session Monitor/
  Source/
    claude_monitor.c        ← current source (the one that gets built)
    claude_monitor_old.c    ← pre-custom-menu version (reference/backup)
    claude-monitor.ahk      ← original AHK prototype (dead code, could be repurposed for hotkey launcher)
  claude_monitor.exe        ← compiled binary
  claude_monitor.cfg        ← persisted position/size (auto-generated)
  HANDOFF.md                ← this file
```

## Build
```
C:\Users\azt12\mingw64\bin\gcc.exe -O2 -mwindows -municode -o claude_monitor.exe Source\claude_monitor.c -lshell32 -luser32 -lgdi32 -ladvapi32
```

## How It Works

### Window Detection
- `EnumWindows` iterates all visible windows
- Filters for `WindowsTerminal.exe` processes
- Matches windows with `?` prefix (Claude Code emoji), high Unicode chars, or "claude" in title
- Extracts session name by stripping the emoji prefix, then splitting on ` — ` or ` - ` (from /rename format)

### JSONL Matching (Session → Activity File)
This is the trickiest part. Each Claude Code session writes to a JSONL file named `<session-uuid>.jsonl` in `~/.claude/projects/<project-hash>/`. The monitor needs to link each terminal window to the correct JSONL.

**Current approach (in order):**
1. Read `~/.claude/history.jsonl` — find `/rename` entries which contain `sessionId`. The last `/rename` per UUID maps a session name to its JSONL file. This is the primary and most reliable method.
2. Read `~/.claude-aliases.json` — maps alias names to UUIDs. Used as fallback for sessions aliased with the old `claude-alias.ps1` tool.
3. Prefix matching — if exact name match fails, tries matching the window title as a prefix of a rename/alias name.
4. Elimination fallback — finds active JSONL files (modified < 10 min ago) not assigned to other sessions, assigns the most recent one. This is a **guess** and can be wrong.

### Activity Detection
- Polls every 2 seconds (POLL_INTERVAL)
- Checks if JSONL file size changed since last poll
- If changed: reads last 4KB of the file, finds the last `"name":"ToolName"` pattern
- Classifies the tool name: Bash, Reading, Writing, Coding, Searching, Browsing, Delegating, Planning, Working
- If no change for 15 seconds (IDLE_THRESHOLD): marks as Idle and flashes the terminal's taskbar button
- Stops flashing when user focuses that terminal window

### Overlay Window
- `WS_POPUP` with `WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED`
- `WM_WINDOWPOSCHANGING` handler forces `hwndInsertAfter = HWND_TOPMOST` on every z-order change (suspended via `g_menuOpen` flag when menus/dialogs are open)
- `WM_NCHITTEST` provides resize zones on all edges/corners, `HTCAPTION` elsewhere for drag
- Registered as AppBar via `SHAppBarMessage` (for taskbar integration)
- Height auto-fits session count, width is user-resizable
- Position/size saved to `claude_monitor.cfg` on every drag/resize and on exit, restored on startup

### Custom Context Menu
- Custom `WS_POPUP | WS_EX_TOPMOST` window owned by the overlay (not `TrackPopupMenu` — system menus can't render above topmost windows)
- Items: Settings (placeholder), Report an Issue (→ GitHub issues/new), App/Author GitHub (→ repo), Exit
- Uses `SetCapture` + a 50ms timer polling `GetAsyncKeyState` to dismiss on any click outside the menu (anywhere on screen)
- Hover highlighting, keyboard support (Escape to close)
- Settings dialog suspends overlay topmost enforcement (`g_menuOpen` flag) so the dialog renders in front

### Colors
- Background: RGB(13, 17, 23) — dark
- Active status: RGB(100, 220, 100) — green
- Idle status: RGB(255, 55, 55) — bright red
- Unknown status (?): RGB(130, 130, 130) — gray
- Border: RGB(48, 54, 61)

## Known Issues / Remaining Work

### Critical: Session Activity Accuracy
The JSONL-to-window matching is unreliable for sessions that:
- Were `/rename`d but the rename isn't in `history.jsonl` (happens when rename occurred in a different project context or the history wasn't flushed)
- Have no alias and no rename history — falls back to guessing by most-recent-modified JSONL

**Root cause:** There is no direct link between a terminal window HWND and a session UUID. The monitor infers the link indirectly.

**Potential fixes to investigate:**
- Walk the terminal's child process tree to find the `claude` node process, extract session UUID from its command-line args or environment
- Check `~/.claude/tasks/<session-uuid>/.lock` files — determine which process holds each lock, match lock-holding PID to terminal window PID
- Match by correlating JSONL write timestamps with window focus timing

### Taskbar Z-Order
The overlay uses `HWND_TOPMOST` which works for normal windows but the Windows 11 taskbar hover previews and search popup live in higher Window Bands (`ZBID_IMMERSIVE_MOGO`, `ZBID_IMMERSIVE_NOTIFICATION`). No `SetWindowPos(HWND_TOPMOST)` can cross band boundaries.

**Known solution (requires admin):** Use `CreateWindowInBand()` with `ZBID_UIACCESS` after elevating via winlogon token duplication. Code exists in the source (UIAccess section) but falls back gracefully without admin. See `Context Dump.txt` in the Computing folder for the full explanation.

**Constraint:** User does not want UAC prompts or admin requirements. Must work out of the box as a regular user. No solution found yet for non-admin taskbar z-order supremacy.

### Settings Window
Currently a placeholder MessageBox. Planned features:
- Background color picker
- Text color picker (active, idle, unknown)
- Font size
- Overlay opacity
- Poll interval
- Idle threshold

### Other
- AHK file could be repurposed as a hotkey launcher (e.g. Ctrl+Shift+M to toggle monitor visibility)
- The `claude_monitor_old.c` file can be deleted once confident the new version is stable
- Should add a `.gitignore` for `claude_monitor.cfg` and `claude_monitor.exe`

## Related Files Outside This Folder
- `~/.claude/history.jsonl` — source of /rename → sessionId mappings
- `~/.claude-aliases.json` — source of alias → UUID mappings
- `~/.claude/projects/C--Users-azt12-OneDrive-Documents-Computing/*.jsonl` — session activity logs
- `C:\Users\azt12\OneDrive\Documents\Computing\Context Dump.txt` — explanation of the UIAccess/CreateWindowInBand approach from a previous instance
- `C:\Users\azt12\AppData\Roaming\Microsoft\Windows\Start Menu\Programs\Startup\hotkeys.ahk` — the main AHK hotkeys script (Ctrl+Shift+F, PrintScreen fix, Japanese keyboard indicator)
