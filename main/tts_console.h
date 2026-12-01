#ifndef TTS_CONSOLE_H_
#define TTS_CONSOLE_H_

class Application;

// Starts the interactive TTS configuration console on the active stdio console (UART0).
// Failure is non-fatal: the normal Xiaozhi application continues to run.
bool InitializeTtsConsole(Application& application);

#endif  // TTS_CONSOLE_H_
