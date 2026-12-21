// Draw ahead (Reflex2DrawAhead): the game's own mouse input is moved ahead by a guess of where the mouse will be when the picture is shown, so that the game already
// draws nearly the right view and the warp has less left to correct: less to stretch or fill at the edges and beside the character. After Draw Ahead in
// reflex2-framewarp-reshade by chasmlol and in Reflex2Warp by JeanueOW (commit 623ab78), both MIT (HSF/third_party/reflex2warp/LICENSE).
//
// The game reads each mouse report from Windows (GetRawInputData). There the few counts of the lead are added, and taken back when the mouse slows down. When it stops
// and no report comes any more, HSF posts the game an empty one that takes back the rest, to the count (lead_book.h). Windows' own registration of the mouse is not
// touched, and HSF's mouse reader sits in another process: it goes on counting what the mouse really did. The warp knows what was lent (camera::record_lead) and
// turns the drawn picture to where the real mouse is.
// To the side only: a game stops the camera when it looks straight up or down, and counts lent there would not come back.
// A game that reads the mouse another way (DirectInput, buffered raw input, the cursor) never comes past here, and nothing changes.
#pragma once
#include <cstdint>

namespace hsf::reflex2::draw_ahead {

void Start();  // hooks GetRawInputData, once
void Stop();   // the add-on is unloaded

// Present thread, for each warped picture: how far the camera turns per count (radians, to the right positive), how long the warp had to cover (qpc ticks), and whether
// all is known that a lead needs. Without a call for a quarter of a second the lead goes back to 0.
void Warped(float radians_per_count, int64_t cover, bool ready);

// About every millisecond (the late-latch thread): takes back what is lent when the mouse has stopped.
void Tick(int64_t now);

}  // namespace hsf::reflex2::draw_ahead
