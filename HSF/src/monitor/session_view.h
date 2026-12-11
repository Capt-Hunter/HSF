#pragma once
// HSF Monitor's pages about recorded sessions: the list, the report of one, its timeline, and two compared. monitor.cpp owns the window, the header and
// the mouse; this draws what is under the header and says what a click on it does.
//
// The list opens a report; a hitch in the report opens the timeline there; COMPARE puts two sessions on the same graphs.
#include <windows.h>

#include <d2d1.h>

#include <string>

namespace hsf::pages {

// The least size the pages are laid out for, in units; a larger window scales them up, and room left over goes to the graphs.
constexpr float WIDTH = 960.f, HEIGHT = 540.f;

enum class Page { none, list, report, timeline, compare };

// Where the sessions are, set once at the start.
void SetFolder(const std::wstring& folder);
const std::wstring& Folder();

void Open(Page page);                        // reads the list again
void OpenSession(const std::wstring& path);  // the report of one
Page Shown();
// One step back: from the timeline to the report, to the list, to the live numbers (Page::none).
void Back();

// The header's words: what is shown.
std::wstring Title();

// Draws below `top` (units); `w` x `h` is the whole window.
void Draw(float w, float h, float top);

// What can be clicked is given to monitor.cpp while drawing (AddHot), by a number of this file's own.
void Click(int id);
// The mouse went down on `id`: true when that starts a drag, which then follows the mouse until it is let go.
bool Press(int id, float x, float y);
void Drag(float x, float y);
// The mouse moved to a place, or left the window (-1): true when the picture changes.
bool Hover(float x, float y);
// The wheel, up being positive: zooms a timeline, scrolls a list. True when the picture changes.
bool Wheel(float notches, float x, float y);
// Something changed by itself, a message that ran out: draw again.
bool Tick();

// Told the page that a session was added or went away.
void Reload();
// Moves a session to the Recycle Bin.
bool Delete(const std::wstring& path);

// In monitor.cpp: a place that can be clicked, and whether the mouse is on it.
void AddHot(const D2D1_RECT_F& at, int id);
bool Over(int id);

}  // namespace hsf::pages
