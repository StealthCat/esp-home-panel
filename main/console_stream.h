#pragma once

/* Read-only copy of the console on a TCP port, for following the log live
 * without a serial cable: `nc <panel> 2323`, then the administrator password.
 * Off unless enabled in the settings. Input after the password is ignored. */
#define CONSOLE_STREAM_PORT 2323

/* Start the listener if the setting is on. Call once the network stack is up. */
void console_stream_start(void);

/* One connection, from password prompt to disconnect (exposed for host tests). */
void console_stream_serve(int client);
