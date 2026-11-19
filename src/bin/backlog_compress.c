#include "private.h"
#include <stdlib.h>
#include <Eina.h>
#include <Emile.h>
#include "backlog_compress.h"

Eina_Binbuf *
backlog_compress(const void *src, size_t len)
{
   Eina_Binbuf *in, *out, *tight;
   size_t blob_len;
   void *blob, *shrunk;

   EINA_SAFETY_ON_NULL_RETURN_VAL(src, NULL);
   if (len == 0) return NULL;

   in = eina_binbuf_manage_new(src, len, EINA_TRUE);
   if (!in) return NULL;
   out = emile_compress(in, EMILE_ZLIB, EMILE_COMPRESSOR_FAST);
   eina_binbuf_free(in);
   if (!out) return NULL;

   /* emile_compress() allocates the worst case and does not shrink it */
   blob_len = eina_binbuf_length_get(out);
   blob = eina_binbuf_string_steal(out);
   eina_binbuf_free(out);
   if (!blob) return NULL;
   /* Eina's managed buffers count the terminator in their size, as
    * eina_binbuf_manage_new() assumes: without it a write through the
    * binbuf overflows by a byte */
   shrunk = realloc(blob, blob_len + 1);
   if (shrunk) blob = shrunk;
   ((unsigned char *)blob)[blob_len] = '\0';
   tight = eina_binbuf_manage_new(blob, blob_len, EINA_FALSE);
   if (!tight) free(blob);
   return tight;
}

Eina_Bool
backlog_uncompress(const Eina_Binbuf *blob, void *dst, size_t len)
{
   Eina_Binbuf *out;
   Eina_Bool ok;

   EINA_SAFETY_ON_NULL_RETURN_VAL(blob, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(dst, EINA_FALSE);
   if (len == 0) return EINA_FALSE;

   /* "read only" only tells Eina not to free dst; emile_expand() writes
    * through the buffer regardless */
   out = eina_binbuf_manage_new(dst, len, EINA_TRUE);
   if (!out) return EINA_FALSE;
   ok = emile_expand(blob, out, EMILE_ZLIB);
   eina_binbuf_free(out);
   return ok;
}

#if defined(BINARY_TYTEST)
#include <assert.h>
#include <malloc.h>
#include <Elementary.h>
#include "termpty.h"
#include "unit_tests.h"

static void
_round_trip(const void *src, size_t len)
{
   Eina_Binbuf *blob = backlog_compress(src, len);
   void *back = malloc(len);

   assert(blob && back);
   assert(backlog_uncompress(blob, back, len));
   assert(memcmp(back, src, len) == 0);
   free(back);
   eina_binbuf_free(blob);
}

int
tytest_backlog_compress(void)
{
   static Termcell cells[256 * 80];
   static unsigned char random[30000];
   const size_t cells_len = sizeof(cells);
   Eina_Binbuf *blob;
   unsigned char *scratch;
   uint32_t seed = 0x12345678;
   size_t i;

   assert(backlog_compress("x", 0) == NULL);

   _round_trip("the quick brown fox jumps over the lazy dog!!!!!", 45);

   _round_trip(cells, cells_len);
   blob = backlog_compress(cells, cells_len);
   assert(blob);
   assert(eina_binbuf_length_get(blob) * 10 < cells_len);
   /* the buffer is not the zlib worst case, 1% more than the source */
   assert(malloc_usable_size((void *)eina_binbuf_string_get(blob)) >=
          eina_binbuf_length_get(blob) + 1);
   assert(malloc_usable_size((void *)eina_binbuf_string_get(blob)) <
          eina_binbuf_length_get(blob) + 64);
   eina_binbuf_free(blob);

   for (i = 0; i < EINA_C_ARRAY_LENGTH(cells); i++)
     {
        cells[i].codepoint = (Eina_Unicode)('A' + (i % 26));
        cells[i].att.fg = (i % 16);
        cells[i].att.bg = ((i / 16) % 8);
        cells[i].att.bold = (i % 7) == 0;
     }
   _round_trip(cells, cells_len);

   for (i = 0; i < sizeof(random); i++)
     {
        seed = seed * 1664525u + 1013904223u;
        random[i] = (unsigned char)(seed >> 24);
     }
   _round_trip(random, sizeof(random));

   scratch = malloc(cells_len);
   assert(scratch);
   blob = backlog_compress(cells, cells_len);
   assert(blob);
   assert(backlog_uncompress(blob, scratch, cells_len));
   assert(!backlog_uncompress(blob, scratch, cells_len - 1));
   eina_binbuf_free(blob);

   blob = backlog_compress(cells, cells_len);
   assert(blob);
   eina_binbuf_remove(blob, eina_binbuf_length_get(blob) / 2,
                      eina_binbuf_length_get(blob));
   assert(!backlog_uncompress(blob, scratch, cells_len));
   eina_binbuf_free(blob);
   free(scratch);
   return 0;
}
#endif
