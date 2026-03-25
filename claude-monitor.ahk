#Requires AutoHotkey v2.0
#SingleInstance Force
#NoTrayIcon

; Claude Session Monitor — micro-SCADA for Claude Code instances
; Shows session alias + activity status in a draggable overlay
; Flashes taskbar button when a session goes idle (finished work)

; --- Configuration ---
POLL_INTERVAL := 2000
IDLE_THRESHOLD := 15000
FLASH_ON_IDLE := true

; --- Win32 API for taskbar flashing ---
FlashWindow(hwnd) {
    ; FLASHWINFO struct: cbSize(4) + hwnd(8) + dwFlags(4) + uCount(4) + dwTimeout(4) = 24 bytes on x64
    buf := Buffer(24, 0)
    NumPut("UInt", 24, buf, 0)
    NumPut("Ptr", hwnd, buf, 4)
    NumPut("UInt", 3 | 12, buf, 4 + A_PtrSize)          ; FLASHW_ALL | FLASHW_TIMERNOFG
    NumPut("UInt", 0, buf, 4 + A_PtrSize + 4)
    NumPut("UInt", 0, buf, 4 + A_PtrSize + 8)
    DllCall("FlashWindowEx", "Ptr", buf)
}

StopFlash(hwnd) {
    buf := Buffer(24, 0)
    NumPut("UInt", 24, buf, 0)
    NumPut("Ptr", hwnd, buf, 4)
    NumPut("UInt", 0, buf, 4 + A_PtrSize)                ; FLASHW_STOP
    DllCall("FlashWindowEx", "Ptr", buf)
}

; --- State tracking ---
class SessionInfo {
    __New() {
        this.alias := ""
        this.status := "Idle"
        this.lastActivity := 0
        this.lastSize := 0
        this.hwnd := 0
        this.wasIdle := false
        this.jsonlPath := ""
    }
}

global sessions := Map()
global overlay := false

; --- Overlay GUI ---
CreateOverlay() {
    global overlay
    ; WS_EX_TOPMOST + WS_EX_NOACTIVATE + WS_EX_TOOLWINDOW + WS_EX_LAYERED
    ; The key is WS_EX_NOACTIVATE (0x08000000) — the window never gets activated,
    ; so the shell's z-order reshuffling on taskbar click never touches it.
    overlay := Gui("+AlwaysOnTop -Caption +ToolWindow +E0x08000000")
    overlay.BackColor := "0d1117"
    overlay.SetFont("s9 cCCCCCC", "Consolas")
    overlay.MarginX := 4
    overlay.MarginY := 2
    overlay.AddText("vLine1 w200 h14", "No sessions")
    overlay.AddText("vLine2 w200 h14", "")
    overlay.OnEvent("Close", (*) => ExitApp())

    monW := A_ScreenWidth
    monH := A_ScreenHeight
    overlay.Show("x" (monW - 220) " y" (monH - 80) " NoActivate")
    WinSetTransparent(210, overlay)

    ; Set topmost once via API after show
    DllCall("SetWindowPos", "Ptr", overlay.Hwnd, "Ptr", -1, "Int", 0, "Int", 0, "Int", 0, "Int", 0, "UInt", 0x0001 | 0x0002 | 0x0010)
}

; --- Classify tool activity ---
ClassifyTool(toolName) {
    if (toolName = "Bash")
        return "Bash"
    if (toolName = "Read")
        return "Reading"
    if (toolName = "Write")
        return "Writing"
    if (toolName = "Edit")
        return "Coding"
    if (toolName = "Grep" || toolName = "Glob")
        return "Searching"
    if (toolName = "WebFetch" || toolName = "WebSearch")
        return "Browsing"
    if (toolName = "Agent")
        return "Delegating"
    if (toolName = "TaskCreate" || toolName = "TaskUpdate")
        return "Planning"
    return "Working"
}

; --- Parse last tool from JSONL ---
GetLastTool(jsonlPath) {
    try {
        f := FileOpen(jsonlPath, "r", "UTF-8")
        if !f
            return ""
        fsize := f.Length
        seekPos := fsize > 4096 ? fsize - 4096 : 0
        f.Seek(seekPos)
        chunk := f.Read()
        f.Close()

        lastTool := ""
        pos := 1
        while (found := InStr(chunk, '"name":"', , pos)) {
            nameStart := found + 8
            nameEnd := InStr(chunk, '"', , nameStart)
            if nameEnd > nameStart
                lastTool := SubStr(chunk, nameStart, nameEnd - nameStart)
            pos := nameEnd + 1
        }
        return lastTool
    } catch {
        return ""
    }
}

; --- Find active Claude sessions ---
ScanSessions() {
    global sessions
    newSessions := Map()

    try {
        winList := WinGetList()
    } catch {
        return
    }

    for hwnd in winList {
        try {
            title := WinGetTitle(hwnd)
            procName := WinGetProcessName(hwnd)
        } catch
            continue

        if !(procName = "WindowsTerminal.exe" || procName = "cmd.exe" || procName = "powershell.exe")
            continue

        if !(InStr(title, "claude") || InStr(title, "Claude"))
            continue

        ; Extract alias from title
        alias := title
        alias := RegExReplace(alias, "^.*?- ", "")
        alias := RegExReplace(alias, "(?i)^claude\s*", "")
        if (alias = "" || alias = title)
            alias := "Session"
        if StrLen(alias) > 12
            alias := SubStr(alias, 1, 12)

        key := String(hwnd)
        if sessions.Has(key) {
            s := sessions[key]
            s.alias := alias
            s.hwnd := hwnd
            newSessions[key] := s
        } else {
            s := SessionInfo()
            s.alias := alias
            s.hwnd := hwnd
            s.lastActivity := A_TickCount
            newSessions[key] := s
        }
    }

    sessions := newSessions
}

; --- Find JSONL files for sessions ---
FindJsonlFiles() {
    global sessions
    claudeDir := EnvGet("USERPROFILE") "\.claude\projects"
    if !DirExist(claudeDir)
        return

    jsonls := []
    try {
        loop files claudeDir "\*\*.jsonl", "R" {
            jsonls.Push({path: A_LoopFileFullPath, time: A_LoopFileTimeModified, size: FileGetSize(A_LoopFileFullPath)})
        }
    }

    ; Sort by modification time descending (bubble sort)
    n := jsonls.Length
    loop n - 1 {
        i := A_Index
        loop n - i {
            j := A_Index + i
            if (jsonls[j].time > jsonls[i].time) {
                tmp := jsonls[i]
                jsonls[i] := jsonls[j]
                jsonls[j] := tmp
            }
        }
    }

    ; Assign JSONL files to sessions
    idx := 1
    for key, s in sessions {
        if idx <= jsonls.Length {
            s.jsonlPath := jsonls[idx].path
            idx++
        }
    }
}

; --- Update session status ---
UpdateStatus() {
    global sessions, IDLE_THRESHOLD, FLASH_ON_IDLE

    for key, s in sessions {
        if (s.jsonlPath = "")
            continue
        try {
            if FileExist(s.jsonlPath) {
                currentSize := FileGetSize(s.jsonlPath)
                if (currentSize != s.lastSize) {
                    s.lastSize := currentSize
                    s.lastActivity := A_TickCount
                    toolName := GetLastTool(s.jsonlPath)
                    s.status := toolName != "" ? ClassifyTool(toolName) : "Working"
                    if s.wasIdle {
                        s.wasIdle := false
                        StopFlash(s.hwnd)
                    }
                }
            }
            elapsed := A_TickCount - s.lastActivity
            if (elapsed > IDLE_THRESHOLD && s.status != "Idle") {
                s.status := "Idle"
                if (FLASH_ON_IDLE && !s.wasIdle) {
                    s.wasIdle := true
                    FlashWindow(s.hwnd)
                }
            }
        } catch
            continue
    }
}

; --- Render overlay ---
RenderOverlay() {
    global sessions, overlay
    if !overlay
        return

    lines := []
    for key, s in sessions
        lines.Push(s.alias ": " s.status)

    while lines.Length < 2
        lines.Push("")

    try {
        overlay["Line1"].Text := lines[1]
        overlay["Line2"].Text := lines[2]
    }

    if (sessions.Count = 0)
        overlay.Hide()
    else {
        try {
            if !WinExist("ahk_id " overlay.Hwnd)
                overlay.Show("NoActivate")
        }
    }
}

; --- Stop flashing when user focuses the window ---
CheckFocusedWindow() {
    global sessions
    hwnd := DllCall("GetForegroundWindow", "Ptr")
    key := String(hwnd)
    if sessions.Has(key) {
        s := sessions[key]
        if s.wasIdle {
            s.wasIdle := false
            StopFlash(s.hwnd)
        }
    }
}

; --- Ensure overlay stays topmost (only acts when displaced) ---
EnsureTopmost() {
    global overlay
    if !overlay
        return
    try {
        ; GetWindow with GW_HWNDPREV (3) — get window above ours
        above := DllCall("GetWindow", "Ptr", overlay.Hwnd, "UInt", 3, "Ptr")
        if (above != 0) {
            ; Something is above us — re-assert topmost
            DllCall("SetWindowPos", "Ptr", overlay.Hwnd, "Ptr", -1, "Int", 0, "Int", 0, "Int", 0, "Int", 0, "UInt", 0x0001 | 0x0002 | 0x0010)
        }
    }
}

; --- Main ---
CreateOverlay()

MainLoop() {
    ScanSessions()
    if (sessions.Count > 0)
        FindJsonlFiles()
    UpdateStatus()
    RenderOverlay()
    CheckFocusedWindow()
}

SetTimer(MainLoop, POLL_INTERVAL)
SetTimer(EnsureTopmost, 100)
