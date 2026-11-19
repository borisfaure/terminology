#ifndef TERMINOLOGY_BACKLOG_COMPRESS_H_
#define TERMINOLOGY_BACKLOG_COMPRESS_H_ 1

/* Compress a backlog page, or any other buffer, with zlib at its fastest
 * level through Emile. src is read in place, not copied, and must stay
 * unchanged until the call returns. Returns a new buffer to free with
 * eina_binbuf_free(), or NULL on failure or if len is 0.
 * Safe to call from a worker thread. */
Eina_Binbuf *backlog_compress(const void *src, size_t len);

/* Expand blob into dst, which holds len bytes. Fails if the blob is
 * corrupt, truncated, or expands to more than len bytes. Emile does not
 * report how many bytes it wrote, so len must be the exact size given to
 * backlog_compress(): a larger len succeeds and leaves the tail of dst
 * untouched. dst is only written to, never freed. Safe to call from a
 * worker thread. */
Eina_Bool backlog_uncompress(const Eina_Binbuf *blob, void *dst, size_t len);

#endif
