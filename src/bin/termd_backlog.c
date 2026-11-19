#include "private.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <Elementary.h>
#include "termpty.h"
#include "termsrv.h"
#include "termd_backlog.h"
#include "backlog_compress.h"

/* A sealed page nobody holds is compressed once it has been idle this
 * long, so that scrolling back to the newest history right after it left
 * the screen does not pay for a rebuild. */
#define COMPRESS_IDLE_SECONDS    5.0
/* Rebuilt pages are cached until their last use is this old. A client that
 * was sent one keeps its own duplicate of the memfd alive. */
#define EXPORT_STALE_SECONDS     60.0
#define COMPRESS_JOBS_MAX        2
#define COMPRESS_ATTEMPTS_MAX    3
/* A blob that saves less than 15% is not worth the rebuilds it costs. */
#define COMPRESS_RATIO_MAX       0.85
/* What dropping the memfd must free, after the blob, the header copy and
 * the allocator's overhead: below it the page costs more resident memory
 * than it saves once fragmentation is counted. */
#define COMPRESS_GAIN_MIN        (16u * 1024)
#define COMPRESS_FIXED_COST      (sizeof(TermSrvBacklogPage) + 32)

_Static_assert(sizeof(Termcell) == sizeof(TermSrvCell),
               "TermSrvCell must mirror Termcell");

typedef enum
{
   PAGE_RAW,
   PAGE_COMPRESSING,
   PAGE_COMPRESSED
} TermDBacklogPageState;

/* A RAW or COMPRESSING page is a mapping of fd. A COMPRESSED page has let
 * go of both: header is a private copy of the page header, and the cells
 * are in blob, to be rebuilt into export_fd when a client asks for the
 * page. */
typedef struct
{
   TermSrvBacklogPage   *header;
   /* What the daemon reads back about the entries is kept here: the memfd
    * is writable by the clients, the header is only ever stored to. */
   uint32_t              entries;
   uint32_t              last_w;
   int                   fd;
   uint32_t              refs;
   TermDBacklogPageState state;
   /* when the page was sealed, or last held or sent: it is compressed or
    * its export dropped once that is old enough */
   double                idle_since;
   uint32_t              attempts;
   size_t                cells_size; /* the bytes of cells in use */
   Eina_Binbuf          *blob;
   int                   export_fd;
} TermDBacklogPage;

typedef struct
{
   TermDBacklog *bl; /* NULL once the store is gone */
   uint32_t      page_id;
   int           fd; /* a duplicate of the page memfd, the worker's own */
   size_t        cells_size;
   Eina_Binbuf  *blob;
} TermDBacklogJob;

struct tag_TermDBacklog
{
   const char       *name;
   TermDBacklogPage *pages; /* oldest first, the head last */
   uint32_t          count;
   uint32_t          alloc;
   uint32_t          first_id;
   uint32_t          max_entries;
   uint32_t          head_cells;
   uint64_t          total_entries;
   Eina_List        *jobs;
};

static TermSrvCell *
_page_cells(TermSrvBacklogPage *header)
{
   return (TermSrvCell *)
      ((unsigned char *)header + TERMSRV_BACKLOG_HEADER_SIZE);
}

static TermDBacklogPage *
_page_find(TermDBacklog *bl, uint32_t page_id)
{
   uint32_t idx = page_id - bl->first_id;

   if (idx >= bl->count)
     return NULL;
   return &bl->pages[idx];
}

static void
_page_export_drop(TermDBacklogPage *page)
{
   if (page->export_fd >= 0)
     close(page->export_fd);
   page->export_fd = -1;
}

static void
_page_close(TermDBacklogPage *page)
{
   if (page->state == PAGE_COMPRESSED)
     {
        free(page->header);
        eina_binbuf_free(page->blob);
        _page_export_drop(page);
        return;
     }
   munmap(page->header, TERMSRV_BACKLOG_PAGE_SIZE);
   close(page->fd);
}

/* The resident memory that compressing the cells of a page into a blob of
 * blob_len bytes frees, the header copy and the allocator's overhead
 * counted. */
static ssize_t
_page_gain(size_t cells_size, size_t blob_len)
{
   size_t resident = (cells_size + 4095) & ~(size_t)4095;

   return (ssize_t)resident - (ssize_t)(blob_len + COMPRESS_FIXED_COST);
}

/* Replace the mapping of a RAW page by a copy of its header, keeping the
 * blob of its cells. Returns EINA_FALSE, and changes nothing, if the copy
 * cannot be made. */
static Eina_Bool
_page_compressed_set(TermDBacklogPage *page, Eina_Binbuf *blob)
{
   TermSrvBacklogPage *copy = malloc(sizeof(*copy));

   if (!copy)
     return EINA_FALSE;
   memcpy(copy, page->header, sizeof(*copy));
   munmap(page->header, TERMSRV_BACKLOG_PAGE_SIZE);
   close(page->fd);
   page->header = copy;
   page->fd = -1;
   page->blob = blob;
   page->state = PAGE_COMPRESSED;
   return EINA_TRUE;
}

static TermSrvBacklogPage *
_page_add(TermDBacklog *bl)
{
   TermDBacklogPage *page;
   char memfd_name[128];
   uint32_t page_id = bl->first_id + bl->count;
   int fd;

   if (bl->count == bl->alloc)
     {
        uint32_t alloc = bl->alloc ? bl->alloc * 2 : 4;
        TermDBacklogPage *pages = realloc(bl->pages, alloc * sizeof(*pages));

        if (!pages)
          {
             ERR("cannot grow the backlog page table of '%s'", bl->name);
             return NULL;
          }
        bl->pages = pages;
        bl->alloc = alloc;
     }

   snprintf(memfd_name, sizeof(memfd_name), "ty-backlog-%s-%u",
            bl->name, page_id);
   fd = memfd_create(memfd_name, MFD_CLOEXEC);
   if (fd < 0)
     {
        ERR("memfd_create: %s", strerror(errno));
        return NULL;
     }
   if (ftruncate(fd, TERMSRV_BACKLOG_PAGE_SIZE) < 0)
     {
        ERR("ftruncate: %s", strerror(errno));
        close(fd);
        return NULL;
     }
   page = &bl->pages[bl->count];
   memset(page, 0, sizeof(*page));
   page->export_fd = -1;
   page->header = mmap(NULL, TERMSRV_BACKLOG_PAGE_SIZE,
                       PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (page->header == MAP_FAILED)
     {
        ERR("mmap: %s", strerror(errno));
        close(fd);
        return NULL;
     }
   page->fd = fd;
   if (bl->count > 0)
     {
        bl->pages[bl->count - 1].idle_since = ecore_time_get();
        bl->pages[bl->count - 1].cells_size =
           bl->head_cells * sizeof(TermSrvCell);
     }
   page->header->magic = TERMSRV_BACKLOG_MAGIC;
   page->header->version = TERMSRV_BACKLOG_VERSION;
   page->header->page_id = page_id;
   bl->count++;
   bl->head_cells = 0;
   return page->header;
}

static void
_evict(TermDBacklog *bl)
{
   while (bl->count > 1)
     {
        uint32_t oldest = bl->pages[0].entries;

        /* the job still reads it; its end evicts again */
        if (bl->pages[0].state == PAGE_COMPRESSING)
          return;
        if (bl->total_entries - oldest < bl->max_entries)
          return;
        _page_close(&bl->pages[0]);
        bl->count--;
        memmove(&bl->pages[0], &bl->pages[1],
                bl->count * sizeof(bl->pages[0]));
        bl->first_id++;
        bl->total_entries -= oldest;
     }
}

TermDBacklog *
termd_backlog_new(const char *name, uint32_t max_entries)
{
   TermDBacklog *bl;

   EINA_SAFETY_ON_NULL_RETURN_VAL(name, NULL);
   bl = calloc(1, sizeof(*bl));
   if (!bl)
     return NULL;
   bl->name = eina_stringshare_add(name);
   bl->max_entries = max_entries;
   return bl;
}

void
termd_backlog_free(TermDBacklog *bl)
{
   TermDBacklogJob *job;
   uint32_t i;

   if (!bl)
     return;
   /* the workers have duplicates of what they read, and their end
    * callbacks must find that nothing is left to update */
   EINA_LIST_FREE(bl->jobs, job)
     job->bl = NULL;
   for (i = 0; i < bl->count; i++)
     _page_close(&bl->pages[i]);
   free(bl->pages);
   eina_stringshare_del(bl->name);
   free(bl);
}

/* Clients follow the head through its atomics without a lock: the cells
 * are written before the width that covers them is published, and a new
 * entry's offset and width before num_entries counts it. */
Eina_Bool
termd_backlog_append(TermDBacklog *bl, const Termcell *cells, ssize_t w,
                     Eina_Bool extends)
{
   TermSrvBacklogPage *head = NULL;
   TermDBacklogPage *head_page = NULL;
   uint32_t n = 0, cur_w, add;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bl, EINA_FALSE);
   EINA_SAFETY_ON_TRUE_RETURN_VAL(w < 0 || (w > 0 && !cells), EINA_FALSE);

   if (bl->count)
     {
        head_page = &bl->pages[bl->count - 1];
        head = head_page->header;
        n = head_page->entries;
     }

   if (extends && n > 0)
     {
        cur_w = head_page->last_w;
        add = MIN((size_t)w, TERMSRV_BACKLOG_ENTRY_MAX_CELLS - cur_w);
        if (add == 0)
          return EINA_TRUE;
        memcpy(_page_cells(head) + bl->head_cells, cells,
               add * sizeof(Termcell));
        atomic_store_explicit(&head->entry_w[n - 1], cur_w + add,
                              memory_order_release);
        head_page->last_w = cur_w + add;
        bl->head_cells += add;
        return EINA_TRUE;
     }

   if (!head || n >= TERMSRV_BACKLOG_PAGE_ENTRIES ||
       bl->head_cells >= TERMSRV_BACKLOG_PAGE_SEAL_CELLS)
     {
        head = _page_add(bl);
        if (!head)
          return EINA_FALSE;
        head_page = &bl->pages[bl->count - 1];
        n = 0;
     }
   add = MIN((size_t)w, TERMSRV_BACKLOG_ENTRY_MAX_CELLS);
   if (add > 0)
     memcpy(_page_cells(head) + bl->head_cells, cells,
            add * sizeof(Termcell));
   head->entry_off[n] = bl->head_cells;
   atomic_store_explicit(&head->entry_w[n], add, memory_order_release);
   atomic_store_explicit(&head->num_entries, n + 1, memory_order_release);
   head_page->entries = n + 1;
   head_page->last_w = add;
   bl->head_cells += add;
   bl->total_entries++;
   _evict(bl);
   return EINA_TRUE;
}

uint32_t
termd_backlog_first_id(const TermDBacklog *bl)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(bl, 0);
   return bl->first_id;
}

uint32_t
termd_backlog_count(const TermDBacklog *bl)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(bl, 0);
   return bl->count;
}

/* Rebuild a COMPRESSED page into a memfd of the layout it had. It
 * expands on the calling thread: up to TERMSRV_BACKLOG_PAGE_SEAL_CELLS
 * cells, which takes some milliseconds. */
static int
_page_export(const TermDBacklog *bl, TermDBacklogPage *page)
{
   char memfd_name[128];
   unsigned char *map;
   size_t map_size = TERMSRV_BACKLOG_HEADER_SIZE + page->cells_size;
   Eina_Bool ok;
   int fd;

   snprintf(memfd_name, sizeof(memfd_name), "ty-export-%s-%u",
            bl->name, page->header->page_id);
   fd = memfd_create(memfd_name, MFD_CLOEXEC);
   if (fd < 0)
     {
        ERR("memfd_create: %s", strerror(errno));
        return -1;
     }
   if (ftruncate(fd, TERMSRV_BACKLOG_PAGE_SIZE) < 0)
     {
        ERR("ftruncate: %s", strerror(errno));
        close(fd);
        return -1;
     }
   map = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (map == MAP_FAILED)
     {
        ERR("mmap: %s", strerror(errno));
        close(fd);
        return -1;
     }
   memcpy(map, page->header, sizeof(*page->header));
   ok = backlog_uncompress(page->blob, map + TERMSRV_BACKLOG_HEADER_SIZE,
                           page->cells_size);
   munmap(map, map_size);
   if (!ok)
     {
        ERR("cannot rebuild page %u of '%s'", page->header->page_id,
            bl->name);
        close(fd);
        return -1;
     }
   page->export_fd = fd;
   return fd;
}

int
termd_backlog_page_fd(TermDBacklog *bl, uint32_t page_id)
{
   TermDBacklogPage *page;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bl, -1);
   page = _page_find(bl, page_id);
   if (!page)
     return -1;
   page->idle_since = ecore_time_get();
   if (page->state != PAGE_COMPRESSED)
     return page->fd;
   if (page->export_fd >= 0)
     return page->export_fd;
   return _page_export(bl, page);
}

Eina_Bool
termd_backlog_page_exists(TermDBacklog *bl, uint32_t page_id)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(bl, EINA_FALSE);
   return _page_find(bl, page_id) != NULL;
}

void
termd_backlog_hold(TermDBacklog *bl, uint32_t page_id)
{
   TermDBacklogPage *page;

   EINA_SAFETY_ON_NULL_RETURN(bl);
   page = _page_find(bl, page_id);
   if (page)
     page->refs++;
}

void
termd_backlog_release(TermDBacklog *bl, uint32_t page_id)
{
   TermDBacklogPage *page;

   EINA_SAFETY_ON_NULL_RETURN(bl);
   page = _page_find(bl, page_id);
   if (page && page->refs > 0)
     {
        page->refs--;
        page->idle_since = ecore_time_get();
     }
}

static void
_job_worker(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   TermDBacklogJob *job = data;
   void *cells;

   cells = mmap(NULL, job->cells_size, PROT_READ, MAP_SHARED, job->fd,
                TERMSRV_BACKLOG_HEADER_SIZE);
   if (cells != MAP_FAILED)
     {
        job->blob = backlog_compress(cells, job->cells_size);
        munmap(cells, job->cells_size);
     }
   close(job->fd);
   job->fd = -1;
}

static void
_job_end(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   TermDBacklogJob *job = data;
   TermDBacklog *bl = job->bl;

   if (bl)
     {
        TermDBacklogPage *page = _page_find(bl, job->page_id);

        bl->jobs = eina_list_remove(bl->jobs, job);
        if (page && page->state == PAGE_COMPRESSING)
          {
             Eina_Bool worthwhile = job->blob &&
                eina_binbuf_length_get(job->blob) <=
                COMPRESS_RATIO_MAX * job->cells_size &&
                _page_gain(job->cells_size,
                           eina_binbuf_length_get(job->blob)) >=
                (ssize_t)COMPRESS_GAIN_MIN;

             page->state = PAGE_RAW;
             if (!job->blob)
               page->attempts++;
             else if (!worthwhile)
               page->attempts = COMPRESS_ATTEMPTS_MAX;
             /* a client got the page meanwhile: it needs the memfd */
             else if (page->refs == 0)
               {
                  if (_page_compressed_set(page, job->blob))
                    job->blob = NULL;
                  else
                    page->attempts++;
               }
          }
        _evict(bl);
     }
   if (job->blob)
     eina_binbuf_free(job->blob);
   free(job);
}

/* Also called by ecore_thread_run() itself when it cannot start the job,
 * and at ecore shutdown, when the worker never ran. */
static void
_job_cancel(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   TermDBacklogJob *job = data;
   TermDBacklog *bl = job->bl;

   if (bl)
     {
        TermDBacklogPage *page = _page_find(bl, job->page_id);

        bl->jobs = eina_list_remove(bl->jobs, job);
        if (page && page->state == PAGE_COMPRESSING)
          {
             page->state = PAGE_RAW;
             page->attempts++;
          }
     }
   if (job->fd >= 0)
     close(job->fd);
   if (job->blob)
     eina_binbuf_free(job->blob);
   free(job);
}

static void
_job_start(TermDBacklog *bl, TermDBacklogPage *page)
{
   TermDBacklogJob *job;

   /* even a blob of nothing could not free enough */
   if (_page_gain(page->cells_size, 0) < (ssize_t)COMPRESS_GAIN_MIN)
     {
        page->attempts = COMPRESS_ATTEMPTS_MAX;
        return;
     }
   job = calloc(1, sizeof(*job));
   if (!job)
     {
        page->attempts++;
        return;
     }
   job->fd = fcntl(page->fd, F_DUPFD_CLOEXEC, 0);
   if (job->fd < 0)
     {
        page->attempts++;
        free(job);
        return;
     }
   job->bl = bl;
   job->page_id = page->header->page_id;
   job->cells_size = page->cells_size;
   page->state = PAGE_COMPRESSING;
   bl->jobs = eina_list_append(bl->jobs, job);
   ecore_thread_run(_job_worker, _job_end, _job_cancel, job);
}

void
termd_backlog_maintain(TermDBacklog *bl, double now)
{
   uint32_t i;

   EINA_SAFETY_ON_NULL_RETURN(bl);
   for (i = 0; i < bl->count; i++)
     {
        TermDBacklogPage *page = &bl->pages[i];

        if (page->export_fd >= 0 && page->refs == 0 &&
            now - page->idle_since >= EXPORT_STALE_SECONDS)
          _page_export_drop(page);
     }
   /* the head is still written to */
   for (i = 0; i + 1 < bl->count &&
        eina_list_count(bl->jobs) < COMPRESS_JOBS_MAX; i++)
     {
        TermDBacklogPage *page = &bl->pages[i];

        if (page->state == PAGE_RAW && page->refs == 0 &&
            page->attempts < COMPRESS_ATTEMPTS_MAX &&
            now - page->idle_since >= COMPRESS_IDLE_SECONDS)
          _job_start(bl, page);
     }
}

uint32_t
termd_backlog_map_write(TermDBacklog *bl, uint32_t first, uint32_t count,
                        void *buf, uint32_t bufsz)
{
   TermSrvMsgBacklogMapReq echo = { .first_page_id = first, .count = 0 };
   uint64_t page_id, end;
   uint32_t off = sizeof(echo);

   EINA_SAFETY_ON_NULL_RETURN_VAL(bl, 0);
   EINA_SAFETY_ON_NULL_RETURN_VAL(buf, 0);
   if (bufsz < sizeof(echo))
     return 0;

   page_id = MAX(first, bl->first_id);
   end = MIN((uint64_t)first + count, (uint64_t)bl->first_id + bl->count);
   if (page_id < end)
     echo.first_page_id = page_id;
   for (; page_id < end; page_id++)
     {
        const TermDBacklogPage *page = &bl->pages[page_id - bl->first_id];

        if (termsrv_backlog_map_page_append(buf, bufsz, &off, page_id,
                                            page->entries,
                                            page->header->entry_w) < 0)
          break;
        echo.count++;
     }
   memcpy(buf, &echo, sizeof(echo));
   return off;
}

#if defined(BINARY_TYTEST)
#include <assert.h>

static void
_test_row_fill(Termcell *cells, int w, Eina_Unicode first)
{
   int i;

   memset(cells, 0, w * sizeof(Termcell));
   for (i = 0; i < w; i++)
     cells[i].codepoint = first + i;
}

static const TermSrvBacklogPage *
_test_page_map(TermDBacklog *bl, uint32_t page_id)
{
   const TermSrvBacklogPage *page;
   int fd = termd_backlog_page_fd(bl, page_id);

   assert(fd >= 0);
   page = mmap(NULL, TERMSRV_BACKLOG_PAGE_SIZE, PROT_READ, MAP_SHARED, fd, 0);
   assert(page != MAP_FAILED);
   assert(page->magic == TERMSRV_BACKLOG_MAGIC);
   assert(page->version == TERMSRV_BACKLOG_VERSION);
   assert(page->page_id == page_id);
   return page;
}

static const TermSrvCell *
_test_page_cells(const TermSrvBacklogPage *page)
{
   return (const TermSrvCell *)
      ((const unsigned char *)page + TERMSRV_BACKLOG_HEADER_SIZE);
}

static void
_test_page_unmap(const TermSrvBacklogPage *page)
{
   munmap((void *)page, TERMSRV_BACKLOG_PAGE_SIZE);
}

/* Test: entries fill pages of TERMSRV_BACKLOG_PAGE_ENTRIES, a row that
 * extends grows the last entry in place, and a client mapping the head
 * follows it live. A page also seals on TERMSRV_BACKLOG_PAGE_SEAL_CELLS,
 * an entry stops growing at TERMSRV_BACKLOG_ENTRY_MAX_CELLS, and extends
 * with nothing to extend starts an entry. */
int
tytest_termd_backlog_pages(void)
{
   const TermSrvBacklogPage *page;
   const TermSrvCell *page_cells;
   TermDBacklog *bl;
   Termcell row[10], *big;
   uint32_t i, last;

   bl = termd_backlog_new("test", 100000);
   assert(bl);
   assert(termd_backlog_count(bl) == 0);
   for (i = 0; i < 600; i++)
     {
        _test_row_fill(row, 1, i);
        assert(termd_backlog_append(bl, row, 1, EINA_FALSE));
     }
   assert(termd_backlog_count(bl) == 3);
   assert(termd_backlog_first_id(bl) == 0);
   page = _test_page_map(bl, 2);
   assert(atomic_load(&page->num_entries) == 600 - 2 * 256);

   for (i = 0; i < 3; i++)
     {
        _test_row_fill(row, 10, 'a' + 10 * i);
        assert(termd_backlog_append(bl, row, 10, i > 0));
     }
   assert(termd_backlog_count(bl) == 3);
   assert(atomic_load(&page->num_entries) == 600 - 2 * 256 + 1);
   last = atomic_load(&page->num_entries) - 1;
   assert(page->entry_off[last] == 600 - 2 * 256);
   assert(atomic_load(&page->entry_w[last]) == 30);
   assert(atomic_load(&page->entry_w[last - 1]) == 1);
   page_cells = _test_page_cells(page);
   assert(page_cells[page->entry_off[last - 1]].codepoint == 599);
   for (i = 0; i < 30; i++)
     assert(page_cells[page->entry_off[last] + i].codepoint == 'a' + i);
   _test_page_unmap(page);

   /* the memfd is writable by the clients: what they put in the head must
    * not steer the daemon */
     {
        TermSrvBacklogPage *rw = mmap(NULL, TERMSRV_BACKLOG_PAGE_SIZE,
                                      PROT_READ | PROT_WRITE, MAP_SHARED,
                                      termd_backlog_page_fd(bl, 2), 0);

        assert(rw != MAP_FAILED);
        atomic_store(&rw->num_entries, 0x7fffffff);
        atomic_store(&rw->entry_w[last], 0xffffffff);
        _test_row_fill(row, 10, 'a');
        assert(termd_backlog_append(bl, row, 10, EINA_TRUE));
        assert(atomic_load(&rw->entry_w[last]) == 40);
        assert(termd_backlog_append(bl, row, 10, EINA_FALSE));
        assert(atomic_load(&rw->num_entries) == last + 2);
        munmap(rw, TERMSRV_BACKLOG_PAGE_SIZE);
     }

   assert(termd_backlog_page_fd(bl, 3) < 0);
   assert(termd_backlog_page_exists(bl, 2));
   assert(!termd_backlog_page_exists(bl, 3));
   termd_backlog_hold(bl, 3);
   termd_backlog_release(bl, 3);
   termd_backlog_free(bl);

   big = calloc(TERMSRV_BACKLOG_ENTRY_MAX_CELLS, sizeof(Termcell));
   assert(big);
   big[0].codepoint = 'x';
   bl = termd_backlog_new("test", 100000);
   assert(bl);
   assert(termd_backlog_append(bl, big, TERMSRV_BACKLOG_ENTRY_MAX_CELLS - 5,
                               EINA_TRUE));
   _test_row_fill(row, 10, 'a');
   assert(termd_backlog_append(bl, row, 10, EINA_TRUE));
   page = _test_page_map(bl, 0);
   assert(atomic_load(&page->num_entries) == 1);
   assert(atomic_load(&page->entry_w[0]) == TERMSRV_BACKLOG_ENTRY_MAX_CELLS);
   page_cells = _test_page_cells(page);
   assert(page_cells[0].codepoint == 'x');
   assert(page_cells[TERMSRV_BACKLOG_ENTRY_MAX_CELLS - 1].codepoint == 'e');
   _test_page_unmap(page);

   assert(termd_backlog_append(bl, row, 1, EINA_FALSE));
   assert(termd_backlog_count(bl) == 2);
   page = _test_page_map(bl, 1);
   assert(atomic_load(&page->num_entries) == 1);
   assert(page->entry_off[0] == 0);
   assert(_test_page_cells(page)[0].codepoint == 'a');
   _test_page_unmap(page);
   termd_backlog_free(bl);
   free(big);
   return 0;
}

/* Test: the oldest pages go once the newer ones hold max_entries, held or
 * not, and a client that got a page's memfd before can still read it. */
int
tytest_termd_backlog_evict(void)
{
   const TermSrvBacklogPage *page;
   TermDBacklog *bl;
   Termcell row[1];
   uint32_t i, kept = 0, buf[64];
   TermSrvMsgBacklogMapReq *echo = (TermSrvMsgBacklogMapReq *)buf;
   int page0_fd;

   bl = termd_backlog_new("test", 300);
   assert(bl);
   _test_row_fill(row, 1, 0);
   assert(termd_backlog_append(bl, row, 1, EINA_FALSE));
   page0_fd = dup(termd_backlog_page_fd(bl, 0));
   assert(page0_fd >= 0);
   termd_backlog_hold(bl, 0);
   for (i = 1; i < 1000; i++)
     {
        _test_row_fill(row, 1, i);
        assert(termd_backlog_append(bl, row, 1, EINA_FALSE));
     }

   assert(termd_backlog_first_id(bl) > 0);
   assert(termd_backlog_page_fd(bl, 0) < 0);
   for (i = 0; i < termd_backlog_count(bl); i++)
     {
        page = _test_page_map(bl, termd_backlog_first_id(bl) + i);
        kept += atomic_load(&page->num_entries);
        _test_page_unmap(page);
     }
   assert(kept >= 300 && kept < 300 + TERMSRV_BACKLOG_PAGE_ENTRIES);
   termd_backlog_release(bl, 0);

   assert(termd_backlog_map_write(bl, 0, 100, buf, sizeof(buf)) >=
          sizeof(*echo));
   assert(echo->first_page_id == termd_backlog_first_id(bl));

   page = mmap(NULL, TERMSRV_BACKLOG_PAGE_SIZE, PROT_READ, MAP_SHARED,
               page0_fd, 0);
   assert(page != MAP_FAILED);
   assert(page->magic == TERMSRV_BACKLOG_MAGIC && page->page_id == 0);
   assert(atomic_load(&page->num_entries) == TERMSRV_BACKLOG_PAGE_ENTRIES);
   assert(_test_page_cells(page)[TERMSRV_BACKLOG_PAGE_ENTRIES - 1].codepoint ==
          TERMSRV_BACKLOG_PAGE_ENTRIES - 1);
   _test_page_unmap(page);
   close(page0_fd);
   termd_backlog_free(bl);
   return 0;
}

static uint32_t
_test_map_width(uint32_t page_id, uint32_t entry)
{
   return (page_id * TERMSRV_BACKLOG_PAGE_ENTRIES + entry) % 7;
}

/* Test: termd_backlog_map_write() lists the widths of the pages asked for
 * that exist, as many as fit, and echoes the range it covers. */
int
tytest_termd_backlog_map(void)
{
   static uint32_t buf[TERMSRV_MAX_MSG_PAYLOAD / sizeof(uint32_t)];
   TermSrvMsgBacklogMapReq *echo = (TermSrvMsgBacklogMapReq *)buf;
   const uint32_t *widths;
   TermDBacklog *bl;
   Termcell row[7];
   uint32_t i, j, len, off, page_id, num_entries, two_pages;

   bl = termd_backlog_new("test", 100000);
   assert(bl);
   _test_row_fill(row, 7, 'a');
   for (i = 0; i < 600; i++)
     assert(termd_backlog_append(bl, row, i % 7, EINA_FALSE));
   assert(termd_backlog_count(bl) == 3);

   len = termd_backlog_map_write(bl, 0, 100, buf, sizeof(buf));
   assert(echo->first_page_id == 0 && echo->count == 3);
   off = sizeof(*echo);
   for (i = 0; i < 3; i++)
     {
        assert(termsrv_backlog_map_page_next(buf, len, &off, &page_id,
                                             &num_entries, &widths) == 1);
        assert(page_id == i);
        assert(num_entries == (i < 2 ? TERMSRV_BACKLOG_PAGE_ENTRIES :
                               600 - 2 * TERMSRV_BACKLOG_PAGE_ENTRIES));
        for (j = 0; j < num_entries; j++)
          assert(widths[j] == _test_map_width(i, j));
     }
   assert(termsrv_backlog_map_page_next(buf, len, &off, &page_id,
                                        &num_entries, &widths) == 0);

   two_pages = sizeof(*echo) +
      2 * (2 + TERMSRV_BACKLOG_PAGE_ENTRIES) * sizeof(uint32_t);
   len = termd_backlog_map_write(bl, 0, 3, buf, two_pages + 4);
   assert(len == two_pages);
   assert(echo->first_page_id == 0 && echo->count == 2);

   len = termd_backlog_map_write(bl, 1, UINT32_MAX, buf, sizeof(buf));
   assert(echo->first_page_id == 1 && echo->count == 2);
   off = sizeof(*echo);
   assert(termsrv_backlog_map_page_next(buf, len, &off, &page_id,
                                        &num_entries, &widths) == 1);
   assert(page_id == 1);

   len = termd_backlog_map_write(bl, 3, 5, buf, sizeof(buf));
   assert(len == sizeof(*echo) && echo->count == 0);
   len = termd_backlog_map_write(bl, 0, 0, buf, sizeof(buf));
   assert(len == sizeof(*echo) && echo->count == 0);
   assert(termd_backlog_map_write(bl, 0, 3, buf, sizeof(*echo) - 1) == 0);
   termd_backlog_free(bl);
   return 0;
}
typedef struct
{
   TermDBacklog *bl;
   Eina_Bool     timed_out;
} Test_Wait;

static Eina_Bool
_test_jobs_poll_cb(void *data)
{
   Test_Wait *wait = data;

   if (eina_list_count(wait->bl->jobs) == 0)
     ecore_main_loop_quit();
   return ECORE_CALLBACK_RENEW;
}

static Eina_Bool
_test_timeout_cb(void *data)
{
   Test_Wait *wait = data;

   wait->timed_out = EINA_TRUE;
   ecore_main_loop_quit();
   return ECORE_CALLBACK_CANCEL;
}

/* Run the main loop until no compression job is left. */
static void
_test_jobs_wait(TermDBacklog *bl)
{
   Test_Wait wait = { bl, EINA_FALSE };
   Ecore_Timer *poll = ecore_timer_add(0.005, _test_jobs_poll_cb, &wait);
   Ecore_Timer *timeout = ecore_timer_add(20.0, _test_timeout_cb, &wait);

   ecore_main_loop_begin();
   assert(!wait.timed_out);
   ecore_timer_del(poll);
   ecore_timer_del(timeout);
}

/* Run the main loop for a while, with nobody to wait for. */
static void
_test_loop_run(double seconds)
{
   Test_Wait wait = { NULL, EINA_FALSE };

   ecore_timer_add(seconds, _test_timeout_cb, &wait);
   ecore_main_loop_begin();
   assert(wait.timed_out);
}

#define TEST_ROW_W 8

static void
_test_pages_fill(TermDBacklog *bl, uint32_t first, uint32_t count)
{
   Termcell row[TEST_ROW_W];
   uint32_t i;

   for (i = first; i < first + count; i++)
     {
        _test_row_fill(row, TEST_ROW_W, 'a' + i % 26);
        assert(termd_backlog_append(bl, row, TEST_ROW_W, EINA_FALSE));
     }
}

/* Compare page_id as a client would read it with the rows
 * _test_pages_fill() stored. */
static void
_test_page_check(TermDBacklog *bl, uint32_t page_id)
{
   const TermSrvBacklogPage *page = _test_page_map(bl, page_id);
   const TermSrvCell *cells = _test_page_cells(page);
   uint32_t i, j, n = atomic_load(&page->num_entries);
   Termcell row[TEST_ROW_W];

   assert(n > 0);
   for (i = 0; i < n; i++)
     {
        uint32_t entry = page_id * TERMSRV_BACKLOG_PAGE_ENTRIES + i;

        _test_row_fill(row, TEST_ROW_W, 'a' + entry % 26);
        assert(atomic_load(&page->entry_w[i]) == TEST_ROW_W);
        assert(page->entry_off[i] == i * TEST_ROW_W);
        for (j = 0; j < TEST_ROW_W; j++)
          assert(!memcmp(&cells[page->entry_off[i] + j], &row[j],
                         sizeof(row[j])));
     }
   _test_page_unmap(page);
}

/* Test: the sealed pages that nobody holds are compressed on threads once
 * idle for 5 seconds and come back byte for byte, a held page is not
 * compressed, a page asked for meanwhile keeps its memfd, the rebuilt
 * memfd outlives the cache and a client holding it, a page being
 * compressed is not evicted before its job ends, and the store can be
 * freed with jobs in flight. */
int
tytest_termd_backlog_compress(void)
{
   TermDBacklog *bl;
   TermDBacklogPage *page;
   const TermSrvBacklogPage *client_page;
   double now;
   int fd, client_fd, raw_fd;

   ecore_init();
   bl = termd_backlog_new("test", 100000);
   assert(bl);
   _test_pages_fill(bl, 0, 600);
   assert(termd_backlog_count(bl) == 3);
   now = ecore_time_get();

   termd_backlog_maintain(bl, now + 1.0);
   assert(eina_list_count(bl->jobs) == 0);
   termd_backlog_maintain(bl, now + 6.0);
   assert(eina_list_count(bl->jobs) == 2);
   _test_jobs_wait(bl);
   assert(_page_find(bl, 0)->state == PAGE_COMPRESSED);
   assert(_page_find(bl, 1)->state == PAGE_COMPRESSED);
   assert(_page_find(bl, 2)->state == PAGE_RAW);
   termd_backlog_maintain(bl, now + 600.0);
   assert(eina_list_count(bl->jobs) == 0);
   assert(_page_find(bl, 2)->state == PAGE_RAW);

   assert(_page_find(bl, 0)->export_fd < 0);
   _test_page_check(bl, 0);
   _test_page_check(bl, 1);
   fd = termd_backlog_page_fd(bl, 0);
   assert(fd == _page_find(bl, 0)->export_fd);
   assert(termd_backlog_page_fd(bl, 0) == fd);
   client_fd = dup(fd);
   assert(client_fd >= 0);
   termd_backlog_hold(bl, 0);
   termd_backlog_maintain(bl, ecore_time_get() + 600.0);
   assert(_page_find(bl, 0)->export_fd == fd);
   termd_backlog_release(bl, 0);
   termd_backlog_maintain(bl, ecore_time_get() + 30.0);
   assert(_page_find(bl, 0)->export_fd == fd);
   termd_backlog_maintain(bl, ecore_time_get() + 600.0);
   assert(_page_find(bl, 0)->export_fd < 0);
   client_page = mmap(NULL, TERMSRV_BACKLOG_PAGE_SIZE, PROT_READ,
                      MAP_SHARED, client_fd, 0);
   assert(client_page != MAP_FAILED);
   assert(client_page->page_id == 0);
   _test_page_unmap(client_page);
   close(client_fd);
   _test_page_check(bl, 0);
   termd_backlog_free(bl);

   /* a held page stays raw */
   bl = termd_backlog_new("test", 100000);
   assert(bl);
   _test_pages_fill(bl, 0, 600);
   termd_backlog_hold(bl, 0);
   termd_backlog_maintain(bl, ecore_time_get() + 6.0);
   assert(eina_list_count(bl->jobs) == 1);
   _test_jobs_wait(bl);
   assert(_page_find(bl, 0)->state == PAGE_RAW);
   assert(_page_find(bl, 1)->state == PAGE_COMPRESSED);

   /* a page that a client takes while it is compressed stays raw */
   termd_backlog_release(bl, 0);
   termd_backlog_maintain(bl, ecore_time_get() + 6.0);
   page = _page_find(bl, 0);
   assert(page->state == PAGE_COMPRESSING);
   raw_fd = termd_backlog_page_fd(bl, 0);
   assert(raw_fd == page->fd);
   termd_backlog_hold(bl, 0);
   _test_jobs_wait(bl);
   page = _page_find(bl, 0);
   assert(page->state == PAGE_RAW && page->fd == raw_fd);
   assert(page->attempts == 0);
   _test_page_check(bl, 0);
   termd_backlog_free(bl);

   /* the oldest page is not evicted while it is compressed */
   bl = termd_backlog_new("test", 300);
   assert(bl);
   _test_pages_fill(bl, 0, 300);
   termd_backlog_maintain(bl, ecore_time_get() + 6.0);
   assert(_page_find(bl, 0)->state == PAGE_COMPRESSING);
   _test_pages_fill(bl, 300, 300);
   assert(termd_backlog_first_id(bl) == 0);
   _test_jobs_wait(bl);
   assert(termd_backlog_first_id(bl) == 1);
   assert(termd_backlog_page_fd(bl, 0) < 0);
   termd_backlog_free(bl);

   /* the end of a job finds its store gone */
   bl = termd_backlog_new("test", 100000);
   assert(bl);
   _test_pages_fill(bl, 0, 600);
   termd_backlog_maintain(bl, ecore_time_get() + 6.0);
   assert(eina_list_count(bl->jobs) == 2);
   termd_backlog_free(bl);
   _test_loop_run(0.3);
   ecore_shutdown();
   return 0;
}
static uint32_t
_test_varying_w(uint32_t entry)
{
   return 20 + (entry * 7) % 50;
}

/* Fill with rows of different widths that compress well, then compare the
 * page header and cells of page_id, as a client reads them, with what was
 * stored. */
static void
_test_varying_check(TermDBacklog *bl, uint32_t page_id)
{
   const TermSrvBacklogPage *page = _test_page_map(bl, page_id);
   const TermSrvCell *cells = _test_page_cells(page);
   Termcell row[70];
   uint32_t i, off = 0, n = atomic_load(&page->num_entries);

   assert(n == TERMSRV_BACKLOG_PAGE_ENTRIES);
   for (i = 0; i < n; i++)
     {
        uint32_t entry = page_id * TERMSRV_BACKLOG_PAGE_ENTRIES + i;
        uint32_t w = _test_varying_w(entry);

        _test_row_fill(row, w, 'a' + entry % 26);
        assert(page->entry_off[i] == off);
        assert(atomic_load(&page->entry_w[i]) == w);
        assert(!memcmp(&cells[off], row, w * sizeof(Termcell)));
        off += w;
     }
   _test_page_unmap(page);
}

/* Test: pages that compression cannot help are left alone for good. */
int
tytest_termd_backlog_compress_skip(void)
{
   TermDBacklog *bl;
   Termcell row[TEST_ROW_W];
   uint32_t i, seed = 12345;

   ecore_init();
   bl = termd_backlog_new("test", 100000);
   assert(bl);
   /* page 0: noise, a blob that is not smaller than 85% of the cells */
   for (i = 0; i < 300; i++)
     {
        unsigned char *bytes = (unsigned char *)row;
        size_t j;

        for (j = 0; j < sizeof(row); j++)
          {
             seed = seed * 1664525u + 1013904223u;
             bytes[j] = seed >> 24;
          }
        assert(termd_backlog_append(bl, row, TEST_ROW_W, EINA_FALSE));
     }
   termd_backlog_maintain(bl, ecore_time_get() + 6.0);
   assert(eina_list_count(bl->jobs) == 1);
   _test_jobs_wait(bl);
   assert(_page_find(bl, 0)->state == PAGE_RAW);
   assert(_page_find(bl, 0)->attempts == 3);
   termd_backlog_maintain(bl, ecore_time_get() + 600.0);
   assert(eina_list_count(bl->jobs) == 0);
   termd_backlog_free(bl);

   /* pages too small to free memory, and pages without any cell */
   bl = termd_backlog_new("test", 100000);
   assert(bl);
   for (i = 0; i < 256; i++)
     assert(termd_backlog_append(bl, NULL, 0, EINA_FALSE));
   _test_row_fill(row, 1, 'a');
   for (i = 0; i < 257; i++)
     assert(termd_backlog_append(bl, row, 1, EINA_FALSE));
   assert(termd_backlog_count(bl) == 3);
   assert(_page_find(bl, 0)->cells_size == 0);
   termd_backlog_maintain(bl, ecore_time_get() + 6.0);
   assert(eina_list_count(bl->jobs) == 0);
   assert(_page_find(bl, 0)->state == PAGE_RAW);
   assert(_page_find(bl, 0)->attempts == 3);
   assert(_page_find(bl, 1)->state == PAGE_RAW);
   assert(_page_find(bl, 1)->attempts == 3);
   termd_backlog_free(bl);
   ecore_shutdown();
   return 0;
}

/* Test: a rebuilt page has the entries it had, of any width. */
int
tytest_termd_backlog_compress_widths(void)
{
   TermDBacklog *bl;
   Termcell row[70];
   uint32_t i;

   ecore_init();
   bl = termd_backlog_new("test", 100000);
   assert(bl);
   for (i = 0; i < 600; i++)
     {
        uint32_t w = _test_varying_w(i);

        _test_row_fill(row, w, 'a' + i % 26);
        assert(termd_backlog_append(bl, row, w, EINA_FALSE));
     }
   termd_backlog_maintain(bl, ecore_time_get() + 6.0);
   _test_jobs_wait(bl);
   assert(_page_find(bl, 0)->state == PAGE_COMPRESSED);
   assert(_page_find(bl, 1)->state == PAGE_COMPRESSED);
   _test_varying_check(bl, 0);
   _test_varying_check(bl, 1);
   termd_backlog_free(bl);
   ecore_shutdown();
   return 0;
}
#endif
