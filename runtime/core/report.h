#pragma once

// Bug reports from players (core/report.cpp): what the release logs on its own so a report carries the cause, and
// the zip a player attaches to a GitHub issue.
namespace report {

// a background thread: a freeze (no new frame for kFreezeSeconds while the window is in front) writes F9's dumps into
// the log once, and a status line goes in every minute (frame rate, guest memory, handles, open files, video memory)
void Start();

// the logs kept (core/log.cpp keeps the last 3 runs), the settings file and the newest crash dump into
// <Desktop>\<game>-report-<time>.zip, the Windows user name taken out of the text files; shows it in Explorer and opens
// GameInfo::issues. True when the zip (or, without tar.exe, a folder) was made. Any thread
bool Create();

}  // namespace report
