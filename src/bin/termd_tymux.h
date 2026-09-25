#ifndef TERMINOLOGY_TERMD_TYMUX_H_
#define TERMINOLOGY_TERMD_TYMUX_H_ 1

typedef struct tag_TermDTymux TermDTymux;

/* Most backlog lines sent to a client attaching mid-stream, bounding how
 * much a slow client is asked to catch up on. */
#define TERMD_TYMUX_ATTACH_BACKLOG_MAX 2000

/* Start the shell (cmd, or the user's shell if NULL) on a new pty whose
 * screen is published in shared memory. The main loop is quit when the
 * shell exits. Returns NULL on failure. */
TermDTymux *termd_tymux_new(const char *name, const char *cmd);

/* Disconnect all clients and hang up the shell. */
void termd_tymux_free(TermDTymux *td);

/* Take ownership of cfd, a freshly accepted connection, and complete the
 * ATTACH handshake. cfd is closed if the handshake fails. */
void termd_tymux_client_add(TermDTymux *td, int cfd);

#endif
