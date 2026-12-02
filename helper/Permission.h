#pragma once

// Microphone permission, checked by the helper itself before it starts any
// input. Starting input without permission makes coreaudiod raise the
// permission prompt from inside its own IO path, where it can stall long
// enough for the audio server to be restarted.

enum class MicrophoneAccess
{
    Granted,
    Undetermined,
    Denied,
};

MicrophoneAccess CheckMicrophoneAccess();

// Shows the system prompt. The completion runs on an arbitrary queue.
void RequestMicrophoneAccess(void (^completion)(bool granted));
