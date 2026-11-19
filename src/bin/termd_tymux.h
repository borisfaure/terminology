#ifndef TERMINOLOGY_TERMD_TYMUX_H_
#define TERMINOLOGY_TERMD_TYMUX_H_ 1

typedef struct tag_TermDTymux TermDTymux;

/* Lines of scrollback the page store keeps for the clients. */
#define TERMD_TYMUX_SCROLLBACK 10000

/* Entries the daemon's own termpty keeps: enough to merge wrapped rows and
 * to resize its terminal, the pages being the scrollback. */
#define TERMD_TYMUX_PTY_BACKLOG 256

/* Start the shell (cmd, or the user's shell if NULL) on a new pty whose
 * screen is published in shared memory. The main loop is quit when the
 * shell exits. Returns NULL on failure. */
TermDTymux *termd_tymux_new(const char *name, const char *cmd);

/* Disconnect all clients and hang up the shell. */
void termd_tymux_free(TermDTymux *td);

/* Tell every attached client the session ended with exit_code, the same
 * way it would if the shell had exited on its own (see _cb_pty_exited() in
 * termd_tymux.c): for use when the daemon itself is being killed, so a
 * client does not mistake that for a detach. Does not touch the shell or
 * the main loop; the caller still quits it and calls termd_tymux_free(),
 * whose own bounded flush of each client's queue gives this message a
 * chance to actually reach the socket, and whose termpty_free() SIGHUPs
 * the shell as usual. A no-op for td == NULL. */
void termd_tymux_signal_exit(TermDTymux *td, int exit_code);

/* Take ownership of cfd, a freshly accepted connection, and complete the
 * ATTACH handshake. cfd is closed if the handshake fails. */
void termd_tymux_client_add(TermDTymux *td, int cfd);

#endif
