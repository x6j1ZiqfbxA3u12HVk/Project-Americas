#pragma once

// AMERICAS_TRACE_WAITS (diagnosis): the title's long kernel waits, who released what they waited
// for, and what that thread waited for before (wait_trace.cpp). Our own code sets some of the
// title's handles directly (a fence's SetEventOnCompletion event): it tells the trace here.

namespace am::rt::hle {

bool wait_trace_on();
// A title's handle set or released by our code (not through the title's imports).
void wait_trace_note_set(void* handle, const char* by);
// What a title's handle is for, as our code knows it ("fence 0x... value 2245"); copied.
void wait_trace_note_purpose(void* handle, const char* text);

}  // namespace am::rt::hle
