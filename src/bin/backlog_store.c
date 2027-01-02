#include "private.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <Elementary.h>
#include "termpty.h"
#include "termsrv.h"
#include "backlog_store.h"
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

/* FreeBSD removed MAP_NORESERVE: there the mapping may count against an
 * overcommit limit, but its untouched pages still use no memory. */
#ifndef MAP_NORESERVE
# define MAP_NORESERVE 0
#endif

/* A page first maps what its entries take at this many cells each, and
 * grows by doubling as its cells need more, up to a whole page: a whole
 * page is 80 MiB of address space, which a 32-bit process, a strict
 * overcommit or a ulimit -v cannot give each page. */
#define PAGE_RESERVE_ENTRY_CELLS 128u

_Static_assert(sizeof(Termcell) == sizeof(TermSrvCell),
               "TermSrvCell must mirror Termcell");

typedef enum
{
   PAGE_RAW,
   PAGE_COMPRESSING,
   PAGE_COMPRESSED,
   PAGE_RESTORING
} BacklogStorePageState;

/* The references that the cells of a page hold on an id */
typedef struct
{
   uint16_t id;
   uint32_t count;
} BacklogStoreRef;

/* sorted by id, outside of the blob: released without a rebuild */
typedef struct
{
   BacklogStoreRef *refs;
   uint32_t         count;
   uint32_t         alloc;
} BacklogStoreRefs;

/* A RAW or COMPRESSING page is a mapping, of fd for a MEMFD store or of
 * anonymous memory. A COMPRESSED page has let go of both: header is a
 * private copy of the page header, and the cells are in blob, to be rebuilt
 * into export_map, and for MEMFD export_fd, when someone asks for the page.
 * The blob is kept with the rebuilt page, which is then dropped without
 * compressing it again. */
typedef struct
{
   TermSrvBacklogPage   *header;
   /* What the store reads back about the page is kept here: the header is
    * only ever stored to, as clients can write to a memfd. */
   uint32_t              id;
   uint32_t              entries;
   uint32_t             *widths; /* entries_per_page of them */
   BacklogStoreRefs      links;
   BacklogStoreRefs      blocks;
   int                   fd;
   uint32_t              refs;
   BacklogStorePageState state;
   /* when the page was sealed, or last held or sent: it is compressed or
    * its export dropped once that is old enough */
   double                idle_since;
   /* the failed tries at compressing the page, or once compress_poor at
    * copying it */
   uint32_t              attempts;
   size_t                cells_size; /* the bytes of cells in use */
   uint32_t              header_size; /* the store's, kept for _page_close() */
   /* What header maps, of the whole page: the head grows it as its cells
    * need, and a sealed page keeps what it had. */
   size_t                map_size;
   Eina_Binbuf          *blob;
   /* blob holds the cells as they are: compression did not help, but the
    * memfd had to go */
   Eina_Bool             stored_raw;
   /* compressing the page would not free enough to be worth it */
   Eina_Bool             compress_poor;
   TermSrvBacklogPage   *export_map;
   size_t                export_size;
   int                   export_fd;
   /* A head being compressed, or compressed, keeps its newest entry here:
    * the blob covers the cells before it. NULL otherwise. */
   TermSrvCell          *tail;
} BacklogStorePage;

typedef enum
{
   JOB_QUEUED,
   JOB_RUNNING,
   JOB_ABANDONED /* taken back before it ran: the worker does nothing */
} BacklogStoreJobClaim;

typedef struct
{
   BacklogStore      *bs; /* NULL once the store is gone */
   uint32_t           page_id;
   /* the worker reads the cells through the page mapping: when the store
    * goes first, or the head grows away from it, it hands that mapping
    * over, and the job unmaps it once it ends */
   const TermSrvCell *cells;
   void              *orphan_map;
   size_t             orphan_size;
   size_t             cells_size;
   /* started to free a memfd: what compression does not help is copied */
   Eina_Bool          pressure;
   Eina_Bool          copy_only;
   /* the head was appended to: its job ends with the page RAW */
   Eina_Bool          discarded;
   Eina_Bool          poor; /* compression was not worth it */
   Eina_Binbuf       *blob;
   Eina_Binbuf       *raw; /* the copy of the cells, if poor under pressure */
   /* whether the worker or _job_abandon() got the job first */
   _Atomic int        claim;
   /* posted by a JOB_RUNNING worker once it no longer reads the cells */
   Eina_Semaphore     done;
} BacklogStoreJob;

/* Who backlog_store_page_fd_async() calls once a rebuild ends */
typedef struct
{
   void (*done)(void *data, uint32_t page_id, int fd);
   void  *data;
} BacklogStoreWaiter;

/* The rebuild of a COMPRESSED page on a thread: for an ANON store into
 * anonymous memory, ahead of its use, for a MEMFD store into a memfd, for
 * the waiters. The worker reads the blob and header of the page: a page
 * that lets go of them first hands them over, and the rebuild is stale. */
typedef struct
{
   BacklogStore       *bs; /* NULL once the store is gone */
   uint32_t            page_id;
   Eina_Binbuf        *blob;
   TermSrvBacklogPage *header;
   Eina_Bool           stored_raw;
   Eina_Bool           stale; /* blob and header are its own */
   Eina_Bool           ending; /* the worker is done with them */
   Eina_Bool           ran; /* else the job was cancelled before it ran */
   uint32_t            header_size;
   size_t              cells_size;
   size_t              map_size;
   size_t              file_size;
   char                memfd_name[128]; /* empty for an ANON store */
   void               *map; /* the rebuilt page, NULL if it failed */
   int                 fd; /* not counted in _memfds until installed */
   Eina_List          *waiters;
} BacklogStoreRebuild;

/* The restore of a COMPRESSED head in place, into a mapping of a whole
 * page: the main loop writes the header and the newest entry back at once,
 * and appends after them, while the worker expands the blob into the cells
 * before them. When the store goes first, it hands the mapping over, and
 * the restore unmaps it once it ends. */
typedef struct
{
   BacklogStore      *bs; /* NULL once the store is gone */
   uint32_t           page_id;
   uint32_t           ready_from; /* the first entry that is not in the blob */
   Eina_Binbuf       *blob;
   Eina_Bool          stored_raw;
   Eina_Bool          ok;
   /* the page is RAW already: the main loop took the restore back */
   Eina_Bool          finished;
   unsigned char     *cells;
   size_t             cells_size;
   void              *orphan_map;
   size_t             orphan_size;
   /* whether the worker or _restore_take_back() got the restore first */
   _Atomic int        claim;
   /* posted by a JOB_RUNNING worker once it wrote the cells */
   Eina_Semaphore     done;
   Eina_List         *waiters;
} BacklogStoreRestore;

struct tag_BacklogStore
{
   const char         *name;
   BacklogStoreBacking backing;
   BacklogStorePage   *pages; /* oldest first, the head last */
   uint32_t            count;
   uint32_t            alloc;
   uint32_t            first_id;
   BacklogStoreGeometry geo;
   uint32_t            head_cells;
   Eina_Bool           last_append_failed; /* the row after it starts an entry */
   /* Appends only set appended: the clock is an Eo call, too dear per
    * row. maintain turns it into last_append, in its own clock. */
   Eina_Bool           appended;
   double              last_append;
   uint64_t            total_entries;
   Eina_List          *jobs;
   Eina_List          *rebuilds;
   Eina_List          *restores;
   void              (*prefetch_cb)(void *data, uint32_t page_id);
   void               *prefetch_data;
   void              (*moved_cb)(void *data, uint32_t page_id);
   void               *moved_data;
   /* evicted pages still held, each a BacklogStorePage of its own */
   Eina_List          *detached;
   /* heads that backlog_store_pop() dropped, after the count pages in
    * pages, the next head first: they come back as heads with their id */
   uint32_t            parked;
   /* the mapping of an evicted page of an ANON store, kept for the next
    * one: a new mapping costs a page fault per 4 KiB its cells fill */
   TermSrvBacklogPage *spare;
   size_t              spare_used; /* the bytes its page had in use */
   size_t              spare_size; /* what it maps */
   size_t              reserve_size; /* what a new page maps */
   size_t              sys_page_size;
   void              (*link_release_cb)(void *data, uint16_t link_id,
                                        uint16_t count);
   void               *link_release_data;
   void              (*block_release_cb)(void *data, uint16_t block_id,
                                         uint16_t count);
   void               *block_release_data;
};

/* Compression jobs not ended yet, of every store */
static unsigned int _jobs_alive = 0;
/* Rebuilds not ended yet, of every store */
static unsigned int _rebuilds_alive = 0;
/* Restores not ended yet, of every store */
static unsigned int _restores_alive = 0;
/* The MEMFD stores of the process share a budget of memfds */
static Eina_List *_memfd_stores = NULL;
static uint32_t _memfds = 0;
static uint32_t _memfd_budget = UINT32_MAX;

static Eina_Bool
_fds_over_budget(void)
{
   return _memfds > _memfd_budget;
}

static void _fds_relieve(void);

void
backlog_store_geometry_get(uint32_t scrollback, size_t sys_page_size,
                           BacklogStoreGeometry *geo)
{
   uint64_t wanted = ((uint64_t)scrollback + 15) / 16;
   uint64_t entries = TERMSRV_BACKLOG_ENTRIES_MIN;
   uint64_t max_entries;

   while (entries < wanted && entries < TERMSRV_BACKLOG_ENTRIES_MAX)
     entries <<= 1;
   max_entries = ROUND_UP((uint64_t)scrollback, entries);
   if (max_entries == 0)
     max_entries = entries;
   if (max_entries > UINT32_MAX)
     max_entries -= entries;
   geo->entries_per_page = entries;
   geo->max_entries = max_entries;
   geo->header_size = termsrv_backlog_header_size(entries, sys_page_size);
   geo->page_size = termsrv_backlog_page_size(geo->header_size);
}

static TermSrvCell *
_page_cells(TermSrvBacklogPage *header, uint32_t header_size)
{
   return (TermSrvCell *)((unsigned char *)header + header_size);
}

/* Not termsrv_backlog_entry_*(): the clients can write the header, so the
 * daemon never trusts the geometry it holds. */
static uint32_t *
_page_entry_off(TermSrvBacklogPage *header)
{
   return (uint32_t *)(header + 1);
}

static _Atomic uint32_t *
_page_entry_w(const BacklogStore *bs, TermSrvBacklogPage *header)
{
   return (_Atomic uint32_t *)(_page_entry_off(header) +
                               bs->geo.entries_per_page);
}

static BacklogStorePage *
_page_find(BacklogStore *bs, uint32_t page_id)
{
   uint32_t idx = page_id - bs->first_id;

   if (idx >= bs->count)
     return NULL;
   return &bs->pages[idx];
}

/* Also finds a parked page, which only a hold may still refer to. */
static BacklogStorePage *
_page_find_held(BacklogStore *bs, uint32_t page_id)
{
   uint32_t idx = page_id - bs->first_id;

   if (idx >= bs->count + bs->parked)
     return NULL;
   return &bs->pages[idx];
}

static Eina_Bool
_page_is_head(const BacklogStore *bs, const BacklogStorePage *page)
{
   return bs->count && (page == &bs->pages[bs->count - 1]);
}

static size_t
_page_tail_size(const BacklogStorePage *page)
{
   if (!page->tail)
     return 0;
   return page->widths[page->entries - 1] * sizeof(TermSrvCell);
}

static void
_page_tail_drop(BacklogStorePage *page)
{
   free(page->tail);
   page->tail = NULL;
}

/* Whether the head may be compressed as a sealed page is: maintain saw no
 * append to it for BACKLOG_QUIET_SECONDS, and it holds more than its
 * newest entry, which stays raw. */
static Eina_Bool
_head_quiet(const BacklogStore *bs, const BacklogStorePage *head, double now)
{
   return (head->entries > 1) && !bs->appended &&
      (now - bs->last_append >= BACKLOG_QUIET_SECONDS);
}

/* The fds of pages are all memfds that _page_memfd_map() opened. */
static void
_page_fd_close(int *fd)
{
   if (*fd < 0)
     return;
   close(*fd);
   *fd = -1;
   _memfds--;
}

static void
_page_export_drop(BacklogStorePage *page)
{
   if (page->export_map)
     munmap(page->export_map, page->export_size);
   page->export_map = NULL;
   _page_fd_close(&page->export_fd);
}

/* The rebuild of page_id whose worker may still read the page */
static BacklogStoreRebuild *
_rebuild_find(BacklogStore *bs, uint32_t page_id)
{
   BacklogStoreRebuild *rebuild;
   Eina_List *l;

   EINA_LIST_FOREACH(bs->rebuilds, l, rebuild)
     {
        if ((rebuild->page_id == page_id) && !rebuild->stale &&
            !rebuild->ending)
          return rebuild;
     }
   return NULL;
}

/* For a COMPRESSED page about to free its blob and header: a rebuild still
 * reading them takes them over. */
static void
_page_rebuild_hand_over(BacklogStore *bs, BacklogStorePage *page)
{
   BacklogStoreRebuild *rebuild = _rebuild_find(bs, page->id);

   if (!rebuild)
     return;
   rebuild->stale = EINA_TRUE;
   page->header = NULL;
   page->blob = NULL;
}

/* A page whose job outlives the store has no header left: the job owns
 * its mapping. */
static void
_page_close(BacklogStore *bs, BacklogStorePage *page)
{
   free(page->widths);
   free(page->links.refs);
   free(page->blocks.refs);
   free(page->tail);
   if (page->state == PAGE_COMPRESSED)
     {
        _page_rebuild_hand_over(bs, page);
        free(page->header);
        eina_binbuf_free(page->blob);
        _page_export_drop(page);
        return;
     }
   if (page->header)
     munmap(page->header, page->map_size);
   _page_fd_close(&page->fd);
}

static void
_page_memfd_name(const BacklogStore *bs, const char *kind, uint32_t page_id,
                 char *memfd_name, size_t len)
{
   snprintf(memfd_name, len, "%s-%s-%u", kind, bs->name, page_id);
}

#if defined(__linux__)
/* Safe to call from any thread: the memfd is not counted in _memfds.
 * The memfd is sealed: clients can only read it. */
static void *
_memfd_map(const char *memfd_name, size_t file_size, size_t size,
           int *fd_out)
{
   void *map;
   int fd;

   fd = memfd_create(memfd_name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
   if (fd < 0)
     {
        ERR("memfd_create: %s", strerror(errno));
        return NULL;
     }
   if (ftruncate(fd, file_size) < 0)
     {
        ERR("ftruncate: %s", strerror(errno));
        close(fd);
        return NULL;
     }
   map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (map == MAP_FAILED)
     {
        ERR("mmap: %s", strerror(errno));
        close(fd);
        return NULL;
     }
   if (termsrv_memfd_seal(fd) < 0)
     {
        ERR("F_ADD_SEALS: %s", strerror(errno));
        munmap(map, size);
        close(fd);
        return NULL;
     }
   *fd_out = fd;
   return map;
}
#else
/* backlog_store_new() makes no MEMFD store off Linux */
static void *
_memfd_map(const char *memfd_name EINA_UNUSED, size_t file_size EINA_UNUSED,
           size_t size EINA_UNUSED, int *fd_out EINA_UNUSED)
{
   return NULL;
}
#endif

static void *
_page_memfd_map(const BacklogStore *bs, const char *kind, uint32_t page_id,
                size_t size, int *fd_out)
{
   char memfd_name[128];
   void *map;

   _page_memfd_name(bs, kind, page_id, memfd_name, sizeof(memfd_name));
   map = _memfd_map(memfd_name, bs->geo.page_size, size, fd_out);
   if (map)
     _memfds++;
   return map;
}

/* Safe to call from any thread. */
static void *
_page_anon_map(size_t size)
{
   void *map;

   map = mmap(NULL, size, PROT_READ | PROT_WRITE,
              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
   if (map == MAP_FAILED)
     {
        ERR("mmap: %s", strerror(errno));
        return NULL;
     }
#if defined(MADV_DONTFORK)
   /* termpty forks the shell: the child would otherwise share the pages
    * copy-on-write until it execs, and the next write to the head would
    * copy it. mremap() keeps it. */
   if (madvise(map, size, MADV_DONTFORK) < 0)
     WRN("madvise: %s", strerror(errno));
#endif
   return map;
}

/* What a page whose cells take cells_size bytes needs mapped, never more
 * than a whole page: the memfd a MEMFD store hands to its clients is
 * geo.page_size bytes, and a mapping must not reach past its end. */
static size_t
_page_used_size(const BacklogStore *bs, size_t cells_size)
{
   size_t used = bs->geo.header_size + cells_size;
   size_t rounded = ROUND_UP(used, bs->sys_page_size);

   return MIN(rounded, bs->geo.page_size);
}

/* Resizes the mapping of size bytes at map to new_size, where it is or
 * elsewhere, its cells kept. fd is its memfd, -1 for anonymous memory.
 * Returns where it is now, or NULL, the mapping then left as it was. */
static void *
_map_resize(void *map, size_t size, size_t new_size, int fd)
{
   void *got;

#if defined(__linux__)
   /* a memfd mapping keeps the write access it had before the seal */
   (void)fd;
   got = mremap(map, size, new_size, MREMAP_MAYMOVE);
   if (got == MAP_FAILED)
     {
        ERR("mremap: %s", strerror(errno));
        return NULL;
     }
#else
   (void)fd;
   got = _page_anon_map(new_size);
   if (!got)
     return NULL;
   memcpy(got, map, MIN(size, new_size));
   munmap(map, size);
#endif
   return got;
}

static void *_head_grow_aside(BacklogStore *bs, BacklogStorePage *head,
                              size_t size);

/* Makes the head map at least its first bytes, doubling what it maps up to
 * a whole page. Its mapping may move; the moved callback is told of every
 * growth. */
static Eina_Bool
_page_grow(BacklogStore *bs, BacklogStorePage *page, size_t bytes)
{
   size_t size = page->map_size;
   void *map;

   if (EINA_LIKELY(bytes <= size))
     return EINA_TRUE;
   while (size < bytes)
     size *= 2;
   size = MIN(size, bs->geo.page_size);
   /* the mapping of a head being restored spans the whole page already,
    * and the worker writes to it */
   if (page->state == PAGE_RESTORING)
     {
        map = page->header;
        if ((bs->backing == BACKLOG_STORE_ANON) &&
            (mprotect((unsigned char *)map + page->map_size,
                      size - page->map_size, PROT_READ | PROT_WRITE) < 0))
          {
             ERR("mprotect: %s", strerror(errno));
             map = NULL;
          }
     }
   else if (page->state == PAGE_COMPRESSING)
     map = _head_grow_aside(bs, page, size);
   else
     map = _map_resize(page->header, page->map_size, size, page->fd);
   if (!map)
     {
        ERR("cannot grow page %u of '%s' to %zu bytes", page->id, bs->name,
            size);
        return EINA_FALSE;
     }
   page->map_size = size;
   page->header = map;
   if (bs->moved_cb)
     bs->moved_cb(bs->moved_data, page->id);
   return EINA_TRUE;
}

/* Map the first size bytes of a new page: anonymous memory, or for a MEMFD
 * store a memfd named "<kind>-<name>-<page_id>" of a whole page, that
 * clients map, returned in *fd_out. *fd_out is -1 otherwise. Returns NULL
 * on failure. */
static void *
_page_map(const BacklogStore *bs, const char *kind, uint32_t page_id,
          size_t size, int *fd_out)
{
   *fd_out = -1;
   if (bs->backing == BACKLOG_STORE_MEMFD)
     return _page_memfd_map(bs, kind, page_id, size, fd_out);
   return _page_anon_map(size);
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
_page_compressed_set(BacklogStorePage *page, Eina_Binbuf *blob)
{
   TermSrvBacklogPage *copy = malloc(page->header_size);

   if (!copy)
     return EINA_FALSE;
   memcpy(copy, page->header, page->header_size);
   munmap(page->header, page->map_size);
   _page_fd_close(&page->fd);
   page->header = copy;
   page->blob = blob;
   page->state = PAGE_COMPRESSED;
   return EINA_TRUE;
}

#if defined(BINARY_TYTEST)
static Eina_Bool _test_fail_page, _test_fail_refs, _test_fail_thread;
/* A restore worker that starts tells it here, then waits for the hold to
 * be released, if there is one. */
static Eina_Semaphore *_test_restore_hold;
static _Atomic int _test_restore_running;
/* The same, for a compression worker once it claimed its job. */
static Eina_Semaphore *_test_job_hold;
static _Atomic int _test_job_running;

void
backlog_store_test_fail_next_page(void)
{
   _test_fail_page = EINA_TRUE;
}

void
backlog_store_test_fail_next_refs(void)
{
   _test_fail_refs = EINA_TRUE;
}

void
backlog_store_test_fail_next_thread(void)
{
   _test_fail_thread = EINA_TRUE;
}
#endif

/* The index of id in refs, or where it would go. */
static uint32_t
_refs_find(const BacklogStoreRefs *refs, uint16_t id)
{
   uint32_t low = 0, high = refs->count;

   while (low < high)
     {
        uint32_t mid = low + (high - low) / 2;

        if (refs->refs[mid].id < id)
          low = mid + 1;
        else
          high = mid;
     }
   return low;
}

static Eina_Bool
_refs_add(BacklogStoreRefs *refs, uint16_t id, uint32_t count)
{
   uint32_t idx = _refs_find(refs, id);

   if (idx < refs->count && refs->refs[idx].id == id)
     {
        refs->refs[idx].count += count;
        return EINA_TRUE;
     }
#if defined(BINARY_TYTEST)
   if (_test_fail_refs)
     {
        _test_fail_refs = EINA_FALSE;
        return EINA_FALSE;
     }
#endif
   if (refs->count == refs->alloc)
     {
        uint32_t alloc = refs->alloc ? refs->alloc * 2 : 4;
        BacklogStoreRef *grown = realloc(refs->refs, alloc * sizeof(*grown));

        if (!grown)
          return EINA_FALSE;
        refs->refs = grown;
        refs->alloc = alloc;
     }
   memmove(&refs->refs[idx + 1], &refs->refs[idx],
           (refs->count - idx) * sizeof(*refs->refs));
   refs->refs[idx].id = id;
   refs->refs[idx].count = count;
   refs->count++;
   return EINA_TRUE;
}

/* Gives back up to count references to id, and how many refs had. */
static uint32_t
_refs_take(BacklogStoreRefs *refs, uint16_t id, uint32_t count)
{
   uint32_t idx = _refs_find(refs, id);

   if (idx >= refs->count || refs->refs[idx].id != id)
     return 0;
   if (count < refs->refs[idx].count)
     {
        refs->refs[idx].count -= count;
        return count;
     }
   count = refs->refs[idx].count;
   refs->count--;
   memmove(&refs->refs[idx], &refs->refs[idx + 1],
           (refs->count - idx) * sizeof(*refs->refs));
   return count;
}

static void
_ref_release(void (*cb)(void *data, uint16_t id, uint16_t count), void *data,
             uint16_t id, uint32_t count)
{
   while (count > 0)
     {
        uint16_t part = MIN(count, (uint32_t)UINT16_MAX);

        if (cb)
          cb(data, id, part);
        count -= part;
     }
}

static void
_links_release(BacklogStore *bs, uint16_t id, uint32_t count)
{
   _ref_release(bs->link_release_cb, bs->link_release_data, id, count);
}

static void
_blocks_release(BacklogStore *bs, uint16_t id, uint32_t count)
{
   _ref_release(bs->block_release_cb, bs->block_release_data, id, count);
}

static void
_page_refs_release(BacklogStore *bs, BacklogStorePage *page)
{
   uint32_t i;

   for (i = 0; i < page->links.count; i++)
     _links_release(bs, page->links.refs[i].id, page->links.refs[i].count);
   for (i = 0; i < page->blocks.count; i++)
     _blocks_release(bs, page->blocks.refs[i].id, page->blocks.refs[i].count);
   free(page->links.refs);
   free(page->blocks.refs);
   memset(&page->links, 0, sizeof(page->links));
   memset(&page->blocks, 0, sizeof(page->blocks));
}

/* The id of the block a codepoint shows, as termpty_block_id_get() reads
 * it, or -1 for a codepoint that shows none. */
static inline int
_block_id(uint32_t codepoint)
{
   if (!(codepoint & 0x80000000))
     return -1;
   return (codepoint >> 18) & 0x1fff;
}

/* Takes back what _page_refs_add() counted for the first links_n cells'
 * hyperlinks and the first blocks_n cells' blocks. */
static void
_page_refs_forget(BacklogStorePage *page, const Termcell *cells,
                  size_t links_n, size_t blocks_n)
{
   size_t i, j;

   for (i = 0; i < links_n; i = j)
     {
        uint16_t id = cells[i].att.link_id;

        for (j = i + 1; j < links_n && cells[j].att.link_id == id; j++)
          ;
        if (id)
          _refs_take(&page->links, id, j - i);
     }
   for (i = 0; i < blocks_n; i = j)
     {
        int id = _block_id(cells[i].codepoint);

        for (j = i + 1; j < blocks_n && _block_id(cells[j].codepoint) == id; j++)
          ;
        if (id >= 0)
          _refs_take(&page->blocks, id, j - i);
     }
}

static Eina_Bool
_page_refs_add(BacklogStorePage *page, const Termcell *cells, size_t n)
{
   size_t i, j;

   for (i = 0; i < n; i = j)
     {
        uint16_t id = cells[i].att.link_id;

        for (j = i + 1; j < n && cells[j].att.link_id == id; j++)
          ;
        if (id && !_refs_add(&page->links, id, j - i))
          {
             _page_refs_forget(page, cells, i, 0);
             return EINA_FALSE;
          }
     }
   for (i = 0; i < n; i = j)
     {
        int id = _block_id(cells[i].codepoint);

        for (j = i + 1; j < n && _block_id(cells[j].codepoint) == id; j++)
          ;
        if ((id >= 0) && !_refs_add(&page->blocks, id, j - i))
          {
             _page_refs_forget(page, cells, n, i);
             return EINA_FALSE;
          }
     }
   return EINA_TRUE;
}

static BacklogStorePage *
_page_new(BacklogStore *bs, uint32_t page_id)
{
   BacklogStorePage *page;

   if (bs->count == bs->alloc)
     {
        uint32_t alloc = bs->alloc ? bs->alloc * 2 : 4;
        BacklogStorePage *pages = realloc(bs->pages, alloc * sizeof(*pages));

        if (!pages)
          {
             ERR("cannot grow the backlog page table of '%s'", bs->name);
             return NULL;
          }
        bs->pages = pages;
        bs->alloc = alloc;
     }

   page = &bs->pages[bs->count];
   memset(page, 0, sizeof(*page));
   page->export_fd = -1;
   page->widths = calloc(bs->geo.entries_per_page, sizeof(uint32_t));
   if (!page->widths)
     return NULL;
   if (bs->spare)
     {
        page->header = bs->spare;
        page->map_size = bs->spare_size;
        page->fd = -1;
        bs->spare = NULL;
        /* what lies past the entries' offsets and widths is never read */
        memset(page->header, 0,
               MIN(bs->geo.header_size, sizeof(TermSrvBacklogPage) +
                   2 * sizeof(uint32_t) * bs->geo.entries_per_page));
     }
   else
     {
        page->map_size = bs->reserve_size;
        page->header = _page_map(bs, "ty-backlog", page_id, page->map_size,
                                 &page->fd);
     }
   if (!page->header)
     {
        free(page->widths);
        return NULL;
     }
   page->id = page_id;
   page->header_size = bs->geo.header_size;
   page->header->magic = TERMSRV_BACKLOG_MAGIC;
   page->header->version = TERMSRV_BACKLOG_VERSION;
   page->header->page_id = page_id;
   page->header->header_size = bs->geo.header_size;
   page->header->entries_per_page = bs->geo.entries_per_page;
   return page;
}

/* A new head, or the parked one, which is still empty. */
static TermSrvBacklogPage *
_page_add(BacklogStore *bs)
{
   BacklogStorePage *page;
   uint32_t page_id = bs->first_id + bs->count;

   if (bs->parked)
     {
        bs->parked--;
        page = &bs->pages[bs->count];
     }
   else
     {
#if defined(BINARY_TYTEST)
        if (_test_fail_page)
          {
             _test_fail_page = EINA_FALSE;
             return NULL;
          }
#endif
        page = _page_new(bs, page_id);
        if (!page)
          return NULL;
     }
   if (bs->count > 0)
     {
        BacklogStorePage *sealed = &bs->pages[bs->count - 1];

        sealed->idle_since = ecore_time_get();
        sealed->cells_size = bs->head_cells * sizeof(TermSrvCell);
        /* what the head was found to be says nothing of the whole page */
        sealed->compress_poor = EINA_FALSE;
        sealed->attempts = 0;
     }
   bs->count++;
   bs->head_cells = 0;
   return page->header;
}

/* Keep the mappings of an evicted page that is still held, until its last
 * release. Nobody can ask for its fds any more. */
static Eina_Bool
_page_detach(BacklogStore *bs, const BacklogStorePage *page)
{
   BacklogStorePage *detached = malloc(sizeof(*detached));

   if (!detached)
     return EINA_FALSE;
   *detached = *page;
   memset(&detached->links, 0, sizeof(detached->links));
   memset(&detached->blocks, 0, sizeof(detached->blocks));
   _page_fd_close(&detached->fd);
   _page_fd_close(&detached->export_fd);
   bs->detached = eina_list_append(bs->detached, detached);
   return EINA_TRUE;
}

/* Keep the mapping of a raw page of an ANON store as the spare, and close
 * the rest of the page. Nothing else maps it: MEMFD pages are not kept, as
 * clients may still map them. */
static Eina_Bool
_page_recycle(BacklogStore *bs, BacklogStorePage *page)
{
   if (bs->backing != BACKLOG_STORE_ANON || bs->spare ||
       page->state != PAGE_RAW)
     return EINA_FALSE;
   bs->spare = page->header;
   bs->spare_size = page->map_size;
   bs->spare_used = page->header_size + page->cells_size;
   page->header = NULL;
   _page_close(bs, page);
   return EINA_TRUE;
}

static void
_evict(BacklogStore *bs)
{
   while (bs->count > 1)
     {
        uint32_t oldest = bs->pages[0].entries;

        /* the job still reads it, and its end evicts again; or the
         * restore writes it, and the next append does */
        if ((bs->pages[0].state == PAGE_COMPRESSING) ||
            (bs->pages[0].state == PAGE_RESTORING))
          return;
        if (bs->total_entries - oldest < bs->geo.max_entries)
          return;
        if (bs->pages[0].refs == 0)
          {
             _page_refs_release(bs, &bs->pages[0]);
             if (!_page_recycle(bs, &bs->pages[0]))
               _page_close(bs, &bs->pages[0]);
          }
        /* without memory to keep it, the page stays until a later append */
        else if (!_page_detach(bs, &bs->pages[0]))
          return;
        else
          _page_refs_release(bs, &bs->pages[0]);
        bs->count--;
        memmove(&bs->pages[0], &bs->pages[1],
                (bs->count + bs->parked) * sizeof(bs->pages[0]));
        bs->first_id++;
        bs->total_entries -= oldest;
     }
}

BacklogStore *
backlog_store_new(const char *name, BacklogStoreBacking backing,
                  uint32_t scrollback)
{
   BacklogStore *bs;
   long sys_page_size;

   EINA_SAFETY_ON_NULL_RETURN_VAL(name, NULL);
#if !defined(__linux__)
   if (backing == BACKLOG_STORE_MEMFD)
     {
        ERR("a store in memfd pages needs Linux");
        return NULL;
     }
#endif
   bs = calloc(1, sizeof(*bs));
   if (!bs)
     return NULL;
   bs->name = eina_stringshare_add(name);
   bs->backing = backing;
   sys_page_size = sysconf(_SC_PAGESIZE);
   bs->sys_page_size = sys_page_size > 0 ? sys_page_size : 4096;
   backlog_store_geometry_get(scrollback, bs->sys_page_size, &bs->geo);
   bs->reserve_size = MIN(_page_used_size(bs, (size_t)bs->geo.entries_per_page *
                                          PAGE_RESERVE_ENTRY_CELLS *
                                          sizeof(TermSrvCell)),
                          bs->geo.page_size);
   if (backing == BACKLOG_STORE_MEMFD)
     _memfd_stores = eina_list_append(_memfd_stores, bs);
   return bs;
}

void
backlog_store_free(BacklogStore *bs)
{
   BacklogStorePage *detached;
   BacklogStoreRebuild *rebuild;
   BacklogStoreRestore *restore;
   BacklogStoreJob *job;
   uint32_t i;

   if (!bs)
     return;
   if (bs->backing == BACKLOG_STORE_MEMFD)
     _memfd_stores = eina_list_remove(_memfd_stores, bs);
   /* a page is not evicted while being compressed, so each job finds its
    * own */
   EINA_LIST_FREE(bs->jobs, job)
     {
        BacklogStorePage *page = _page_find(bs, job->page_id);

        job->bs = NULL;
        if (job->orphan_map)
          continue;
        if (!page)
          {
             ERR("no page %u for its compression job", job->page_id);
             continue;
          }
        job->orphan_map = page->header;
        job->orphan_size = page->map_size;
        page->header = NULL;
     }
   EINA_LIST_FREE(bs->restores, restore)
     {
        BacklogStorePage *page = _page_find(bs, restore->page_id);

        restore->bs = NULL;
        if (restore->finished || !page || (page->state != PAGE_RESTORING))
          continue;
        restore->orphan_map = page->header;
        restore->orphan_size = bs->geo.page_size;
        page->header = NULL;
     }
   for (i = 0; i < bs->count + bs->parked; i++)
     {
        _page_refs_release(bs, &bs->pages[i]);
        _page_close(bs, &bs->pages[i]);
     }
   EINA_LIST_FREE(bs->detached, detached)
     {
        _page_close(bs, detached);
        free(detached);
     }
   EINA_LIST_FREE(bs->rebuilds, rebuild)
     rebuild->bs = NULL;
   if (bs->spare)
     munmap(bs->spare, bs->spare_size);
   free(bs->pages);
   eina_stringshare_del(bs->name);
   free(bs);
}

static Eina_Bool _page_reopen(BacklogStore *bs, BacklogStorePage *page);
static BacklogStoreRestore *_restore_new(BacklogStore *bs,
                                         BacklogStorePage *page);
static void _restore_run(BacklogStoreRestore *restore);

static void _job_discard(BacklogStore *bs, BacklogStorePage *page);

/* Make the head writable, its newest entry readable, before it is written
 * to or read: a head being compressed is left to its job, whose result
 * will be discarded, a compressed head starts its restore, the cells
 * before its newest entry come back later. If the restore cannot start,
 * this expands the head on the main loop. */
static Eina_Bool
_head_restore(BacklogStore *bs, BacklogStorePage *head)
{
   BacklogStoreRestore *restore;

   if (EINA_LIKELY(head->state == PAGE_RAW) ||
       (head->state == PAGE_RESTORING))
     return EINA_TRUE;
   if (head->state == PAGE_COMPRESSING)
     {
        _job_discard(bs, head);
        return EINA_TRUE;
     }
   if (head->state == PAGE_COMPRESSED)
     {
        restore = _restore_new(bs, head);
        if (restore)
          {
             _restore_run(restore);
             return EINA_TRUE;
          }
     }
   if (_page_reopen(bs, head))
     return EINA_TRUE;
   ERR("cannot restore the head %u of '%s'", head->id, bs->name);
   return EINA_FALSE;
}

/* Clients follow the head through its atomics without a lock: the cells
 * are written before the width that covers them is published, and a new
 * entry's offset and width before num_entries counts it. A row that fails
 * is lost, so the one after it cannot continue the entry before it: it
 * starts a new one. */
Eina_Bool
backlog_store_append(BacklogStore *bs, const Termcell *cells, ssize_t w,
                     BacklogStoreJoin join, Eina_Bool refs,
                     BacklogStoreSaved *saved)
{
   TermSrvBacklogPage *head = NULL;
   BacklogStorePage *head_page = NULL;
   uint32_t n = 0, cur_w, add, first_id;
   Eina_Bool added = EINA_FALSE;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, EINA_FALSE);
   EINA_SAFETY_ON_TRUE_RETURN_VAL(w < 0 || (w > 0 && !cells), EINA_FALSE);
   first_id = bs->first_id;
   bs->appended = EINA_TRUE;
   if (bs->last_append_failed)
     join = BACKLOG_STORE_NEW;

   if (bs->count)
     {
        head_page = &bs->pages[bs->count - 1];
        if (!_head_restore(bs, head_page))
          goto failed;
        head = head_page->header;
        n = head_page->entries;
     }

   if ((join == BACKLOG_STORE_EXTEND_WRAPPED) && n > 0)
     {
        cur_w = head_page->widths[n - 1];
        if (!cur_w ||
            !_page_cells(head, bs->geo.header_size)
            [bs->head_cells - 1].att.autowrapped)
          join = BACKLOG_STORE_NEW;
     }
   if (join && n > 0)
     {
        cur_w = head_page->widths[n - 1];
        add = MIN((size_t)w, TERMSRV_BACKLOG_ENTRY_MAX_CELLS - cur_w);
        if (add > 0)
          {
             if (!_page_grow(bs, head_page, bs->geo.header_size +
                             (bs->head_cells + add) * sizeof(Termcell)))
               goto failed;
             head = head_page->header;
             if (refs && !_page_refs_add(head_page, cells, add))
               goto failed;
             memcpy(_page_cells(head, bs->geo.header_size) + bs->head_cells,
                    cells, add * sizeof(Termcell));
             atomic_store_explicit(&_page_entry_w(bs, head)[n - 1],
                                   cur_w + add, memory_order_release);
             head_page->widths[n - 1] = cur_w + add;
             bs->head_cells += add;
          }
     }
   else
     {
        if (!head || n >= bs->geo.entries_per_page ||
            bs->head_cells >= TERMSRV_BACKLOG_PAGE_SEAL_CELLS)
          {
             head = _page_add(bs);
             if (!head)
               goto failed;
             head_page = &bs->pages[bs->count - 1];
             n = 0;
             added = EINA_TRUE;
          }
        add = MIN((size_t)w, TERMSRV_BACKLOG_ENTRY_MAX_CELLS);
        if (!_page_grow(bs, head_page, bs->geo.header_size +
                        (bs->head_cells + add) * sizeof(Termcell)))
          goto failed;
        head = head_page->header;
        if (refs && !_page_refs_add(head_page, cells, add))
          goto failed;
        if (add > 0)
          memcpy(_page_cells(head, bs->geo.header_size) + bs->head_cells,
                 cells, add * sizeof(Termcell));
        _page_entry_off(head)[n] = bs->head_cells;
        atomic_store_explicit(&_page_entry_w(bs, head)[n], add,
                              memory_order_release);
        atomic_store_explicit(&head->num_entries, n + 1,
                              memory_order_release);
        head_page->entries = n + 1;
        head_page->widths[n] = add;
        bs->head_cells += add;
        bs->total_entries++;
        n++;
        /* only then can the oldest page go */
        if ((bs->count > 1) &&
            (bs->total_entries - bs->pages[0].entries >= bs->geo.max_entries))
          _evict(bs);
     }
   /* a flood fills pages faster than maintain runs */
   if (added && _fds_over_budget())
     {
        _fds_relieve();
        /* a job end that it ran may have evicted pages */
        head_page = &bs->pages[bs->count - 1];
     }
   if (saved)
     {
        saved->w = head_page->widths[n - 1];
        saved->cells = (Termcell *)_page_cells(head, bs->geo.header_size) +
           bs->head_cells - saved->w;
        saved->added = add;
        saved->pages_changed = added || (first_id != bs->first_id);
     }
   bs->last_append_failed = EINA_FALSE;
   return EINA_TRUE;

failed:
   bs->last_append_failed = EINA_TRUE;
   return EINA_FALSE;
}

void
backlog_store_link_release_cb_set(BacklogStore *bs,
                                  void (*cb)(void *data, uint16_t link_id,
                                             uint16_t count),
                                  void *data)
{
   EINA_SAFETY_ON_NULL_RETURN(bs);
   bs->link_release_cb = cb;
   bs->link_release_data = data;
}

void
backlog_store_block_release_cb_set(BacklogStore *bs,
                                   void (*cb)(void *data, uint16_t block_id,
                                              uint16_t count),
                                   void *data)
{
   EINA_SAFETY_ON_NULL_RETURN(bs);
   bs->block_release_cb = cb;
   bs->block_release_data = data;
}

uint32_t
backlog_store_first_id(const BacklogStore *bs)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, 0);
   return bs->first_id;
}

uint32_t
backlog_store_count(const BacklogStore *bs)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, 0);
   return bs->count;
}

uint32_t
backlog_store_next_id(const BacklogStore *bs)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, 0);
   return bs->first_id + bs->count + bs->parked;
}

void
backlog_store_first_id_set(BacklogStore *bs, uint32_t first_id)
{
   EINA_SAFETY_ON_NULL_RETURN(bs);
   EINA_SAFETY_ON_TRUE_RETURN(bs->count || bs->parked || bs->detached);
   bs->first_id = first_id;
}

const BacklogStoreGeometry *
backlog_store_geometry(const BacklogStore *bs)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, NULL);
   return &bs->geo;
}

void
backlog_store_scrollback_set(BacklogStore *bs, uint32_t scrollback)
{
   uint64_t epp, max_entries;

   EINA_SAFETY_ON_NULL_RETURN(bs);
   epp = bs->geo.entries_per_page;
   max_entries = ROUND_UP((uint64_t)scrollback, epp);
   if (max_entries == 0)
     max_entries = epp;
   if (max_entries > UINT32_MAX)
     max_entries -= epp;
   bs->geo.max_entries = max_entries;
   _evict(bs);
}

Termcell *
backlog_store_newest_get(BacklogStore *bs, uint32_t *w, uint32_t *page_id)
{
   BacklogStorePage *head;
   uint32_t n;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, NULL);
   if (!bs->count)
     return NULL;
   head = &bs->pages[bs->count - 1];
   n = head->entries;
   if ((n == 0) || !_head_restore(bs, head))
     return NULL;
   *w = head->widths[n - 1];
   *page_id = head->id;
   return (Termcell *)_page_cells(head->header, head->header_size) +
      bs->head_cells - *w;
}

const Termcell *
backlog_store_head_tail_get(const BacklogStore *bs, uint32_t *w)
{
   const BacklogStorePage *head;
   uint32_t n;

   EINA_SAFETY_ON_NULL_RETURN_VAL(w, NULL);
   *w = 0;
   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, NULL);
   if (!bs->count)
     return NULL;
   head = &bs->pages[bs->count - 1];
   n = head->entries;
   if (n == 0)
     return NULL;
   *w = head->widths[n - 1];
   if (head->tail)
     return (const Termcell *)head->tail;
   return (const Termcell *)_page_cells(head->header, head->header_size) +
      bs->head_cells - *w;
}

void
backlog_store_page_dirty(BacklogStore *bs, uint32_t page_id)
{
   BacklogStorePage *page;

   EINA_SAFETY_ON_NULL_RETURN(bs);
   page = _page_find(bs, page_id);
   if (!page)
     return;
   page->idle_since = ecore_time_get();
   if (page->state != PAGE_RAW && !_page_reopen(bs, page))
     ERR("page %u of '%s' was written to, its compressed copy is stale",
         page_id, bs->name);
}

static size_t
_page_memory(const BacklogStorePage *page, size_t cells_size)
{
   size_t bytes = page->header_size + _page_tail_size(page);

   if (page->state != PAGE_COMPRESSED)
     return bytes + cells_size;
   bytes += eina_binbuf_length_get(page->blob);
   if (page->export_map)
     bytes += page->header_size + cells_size;
   return bytes;
}

size_t
backlog_store_memory_get(const BacklogStore *bs)
{
   const BacklogStoreRestore *restore;
   const BacklogStorePage *page;
   const Eina_List *l;
   size_t bytes = 0;
   uint32_t i;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, 0);
   for (i = 0; i < bs->count; i++)
     {
        page = &bs->pages[i];
        bytes += _page_memory(page, (i + 1 == bs->count) ?
                              bs->head_cells * sizeof(TermSrvCell) :
                              page->cells_size);
     }
   /* the heads pop parked hold no entry */
   for (; i < bs->count + bs->parked; i++)
     bytes += _page_memory(&bs->pages[i], 0);
   EINA_LIST_FOREACH(bs->detached, l, page)
     bytes += _page_memory(page, page->cells_size);
   EINA_LIST_FOREACH(bs->restores, l, restore)
     {
        if (restore->blob)
          bytes += eina_binbuf_length_get(restore->blob);
     }
   if (bs->spare)
     bytes += bs->spare_used;
   return bytes;
}

/* Write cells_size bytes of cells back from their blob. Safe to call from
 * any thread. */
static Eina_Bool
_cells_expand(unsigned char *cells, const Eina_Binbuf *blob,
              Eina_Bool stored_raw, size_t cells_size)
{
   if (stored_raw)
     {
        memcpy(cells, eina_binbuf_string_get(blob), cells_size);
        return EINA_TRUE;
     }
   return backlog_uncompress(blob, cells, cells_size);
}

/* Write a page back from its header and the blob of its cells into map.
 * Safe to call from any thread. */
static Eina_Bool
_page_rebuild(unsigned char *map, const TermSrvBacklogPage *header,
              uint32_t header_size, const Eina_Binbuf *blob,
              Eina_Bool stored_raw, size_t cells_size)
{
   memcpy(map, header, header_size);
   return _cells_expand(map + header_size, blob, stored_raw, cells_size);
}

/* Rebuild a COMPRESSED page into export_map, in the layout it had, mapped
 * as far as its cells go: the head it may become again grows it. The memfd
 * of a MEMFD store still has the size of a whole page, which clients map.
 * It expands on the calling thread: up to TERMSRV_BACKLOG_PAGE_SEAL_CELLS
 * cells, which takes some milliseconds. */
static Eina_Bool
_page_export(const BacklogStore *bs, BacklogStorePage *page)
{
   size_t size = _page_used_size(bs, page->cells_size);
   size_t blob_cells_size = page->cells_size - _page_tail_size(page);
   unsigned char *map;
   int fd;

   map = _page_map(bs, "ty-export", page->id, size, &fd);
   if (!map)
     return EINA_FALSE;
   if (!_page_rebuild(map, page->header, page->header_size, page->blob,
                      page->stored_raw, blob_cells_size))
     {
        ERR("cannot rebuild page %u of '%s'", page->id,
            bs->name);
        munmap(map, size);
        _page_fd_close(&fd);
        return EINA_FALSE;
     }
   if (page->tail)
     memcpy(map + page->header_size + blob_cells_size, page->tail,
            _page_tail_size(page));
   page->export_map = (TermSrvBacklogPage *)map;
   page->export_size = size;
   page->export_fd = fd;
   return EINA_TRUE;
}

/* Map a whole page for the restore of page_id, writable for its first size
 * bytes: the head grows in place from there while the worker writes the
 * cells before. A memfd mapping can only be made writable before it is
 * sealed, so all of it is. */
static unsigned char *
_restore_map(const BacklogStore *bs, uint32_t page_id, size_t size,
             int *fd_out)
{
   void *map;

   *fd_out = -1;
#if defined(BINARY_TYTEST)
   if (_test_fail_page)
     {
        _test_fail_page = EINA_FALSE;
        ERR("cannot map page %u of '%s' to restore it", page_id, bs->name);
        return NULL;
     }
#endif
   if (bs->backing == BACKLOG_STORE_MEMFD)
     return _page_memfd_map(bs, "ty-backlog", page_id, bs->geo.page_size,
                            fd_out);
   map = mmap(NULL, bs->geo.page_size, PROT_NONE,
              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
   if (map == MAP_FAILED)
     {
        ERR("mmap: %s", strerror(errno));
        return NULL;
     }
   if (mprotect(map, size, PROT_READ | PROT_WRITE) < 0)
     {
        ERR("mprotect: %s", strerror(errno));
        munmap(map, bs->geo.page_size);
        return NULL;
     }
#if defined(MADV_DONTFORK)
   if (madvise(map, bs->geo.page_size, MADV_DONTFORK) < 0)
     WRN("madvise: %s", strerror(errno));
#endif
   return map;
}

/* The restore of page_id that has not made it RAW yet */
static BacklogStoreRestore *
_restore_find(const BacklogStore *bs, uint32_t page_id)
{
   BacklogStoreRestore *restore;
   const Eina_List *l;

   EINA_LIST_FOREACH(bs->restores, l, restore)
     {
        if ((restore->page_id == page_id) && !restore->finished)
          return restore;
     }
   return NULL;
}

/* Start restoring the COMPRESSED head page in place: once this returns, it
 * is RESTORING, writable, and its newest entry is back. Its waiters are to
 * be added before _restore_run(), which may end it at once. A restore
 * counts as an append for the quiet rule. Returns NULL, the page left as it
 * was, if it cannot be mapped. */
static BacklogStoreRestore *
_restore_new(BacklogStore *bs, BacklogStorePage *page)
{
   BacklogStoreRestore *restore;
   size_t tail_size = _page_tail_size(page);
   size_t blob_cells_size = page->cells_size - tail_size;
   size_t size = MIN(MAX(page->map_size,
                         _page_used_size(bs, page->cells_size)),
                     bs->geo.page_size);
   unsigned char *map;
   int fd;

   /* the blob is someone else's to read too: _page_reopen() handles it */
   if (page->export_map || _rebuild_find(bs, page->id))
     return NULL;
   restore = calloc(1, sizeof(*restore));
   if (!restore || !eina_semaphore_new(&restore->done, 0))
     {
        ERR("cannot restore page %u of '%s' in place", page->id, bs->name);
        free(restore);
        return NULL;
     }
   map = _restore_map(bs, page->id, size, &fd);
   if (!map)
     {
        eina_semaphore_free(&restore->done);
        free(restore);
        return NULL;
     }
   memcpy(map, page->header, page->header_size);
   memcpy(map + page->header_size + blob_cells_size, page->tail, tail_size);
   free(page->header);
   _page_tail_drop(page);
   restore->bs = bs;
   restore->page_id = page->id;
   restore->ready_from = page->entries - 1;
   restore->blob = page->blob;
   restore->stored_raw = page->stored_raw;
   restore->cells = map + page->header_size;
   restore->cells_size = blob_cells_size;
   atomic_init(&restore->claim, JOB_QUEUED);
   page->header = (TermSrvBacklogPage *)map;
   page->map_size = size;
   page->fd = fd;
   page->blob = NULL;
   page->stored_raw = EINA_FALSE;
   page->attempts = 0;
   page->compress_poor = EINA_FALSE;
   page->state = PAGE_RESTORING;
   bs->appended = EINA_TRUE;
   bs->restores = eina_list_append(bs->restores, restore);
   _restores_alive++;
   return restore;
}

static void
_restore_worker(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   BacklogStoreRestore *restore = data;
   int queued = JOB_QUEUED;

   if (!atomic_compare_exchange_strong(&restore->claim, &queued,
                                       JOB_RUNNING))
     return;
#if defined(BINARY_TYTEST)
   atomic_store(&_test_restore_running, 1);
   if (_test_restore_hold)
     eina_semaphore_lock(_test_restore_hold);
#endif
   restore->ok = _cells_expand(restore->cells, restore->blob,
                               restore->stored_raw, restore->cells_size);
   eina_semaphore_release(&restore->done, 1);
}

static void
_restore_free(BacklogStoreRestore *restore)
{
   void *waiter;

   if (restore->orphan_map)
     munmap(restore->orphan_map, restore->orphan_size);
   eina_binbuf_free(restore->blob);
   eina_semaphore_free(&restore->done);
   EINA_LIST_FREE(restore->waiters, waiter)
     free(waiter);
   _restores_alive--;
   free(restore);
}

/* Make page RAW once its cells are all back, and unmap what its mapping
 * reserved beyond what the head writes: later growth goes through
 * _page_grow() again. If the blob could not be expanded, the entries
 * before ready_from read zeros. */
static void
_restore_finish(BacklogStore *bs, BacklogStorePage *page,
                BacklogStoreRestore *restore)
{
   if (!restore->ok)
     ERR("cannot restore the cells of page %u of '%s'", page->id, bs->name);
   restore->finished = EINA_TRUE;
   eina_binbuf_free(restore->blob);
   restore->blob = NULL;
   page->state = PAGE_RAW;
   if ((page->map_size < bs->geo.page_size) &&
       (munmap((unsigned char *)page->header + page->map_size,
               bs->geo.page_size - page->map_size) < 0))
     ERR("munmap: %s", strerror(errno));
}

/* Finish the restore of page, unless the main loop took it back already,
 * then give the waiters the head's memfd. Also called when the worker never
 * ran: the cells are then expanded here. */
static void
_restore_end(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   BacklogStoreRestore *restore = data;
   BacklogStore *bs = restore->bs;
   BacklogStoreWaiter *waiter;
   BacklogStorePage *page;
   int queued = JOB_QUEUED;

   if (!bs)
     {
        _restore_free(restore);
        return;
     }
   if (!restore->finished)
     {
        if (atomic_compare_exchange_strong(&restore->claim, &queued,
                                           JOB_ABANDONED))
          restore->ok = _cells_expand(restore->cells, restore->blob,
                                      restore->stored_raw,
                                      restore->cells_size);
        page = _page_find(bs, restore->page_id);
        if (page && (page->state == PAGE_RESTORING))
          _restore_finish(bs, page, restore);
        else
          ERR("no page %u for its restore", restore->page_id);
     }
   /* a waiter may free the store */
   while (restore->bs && restore->waiters)
     {
        waiter = eina_list_data_get(restore->waiters);
        restore->waiters = eina_list_remove_list(restore->waiters,
                                                 restore->waiters);
        waiter->done(waiter->data, restore->page_id,
                     backlog_store_page_fd(bs, restore->page_id));
        free(waiter);
     }
   if (restore->bs)
     {
        bs->restores = eina_list_remove(bs->restores, restore);
        if (bs->prefetch_cb)
          bs->prefetch_cb(bs->prefetch_data, restore->page_id);
     }
   _restore_free(restore);
}

static void
_restore_run(BacklogStoreRestore *restore)
{
#if defined(BINARY_TYTEST)
   if (_test_fail_thread)
     {
        /* as ecore_thread_run() does when it cannot start the worker */
        _test_fail_thread = EINA_FALSE;
        _restore_end(restore, NULL);
        return;
     }
#endif
   /* when the thread cannot run, the cancel callback is called at once */
   ecore_thread_run(_restore_worker, _restore_end, _restore_end, restore);
}

/* Finish the restore of page now: expand its cells here if the worker has
 * not started, or wait for the worker. Its end then only answers the
 * waiters. */
static Eina_Bool
_restore_take_back(BacklogStore *bs, BacklogStorePage *page)
{
   BacklogStoreRestore *restore = _restore_find(bs, page->id);
   int queued = JOB_QUEUED;

   if (!restore)
     {
        ERR("no restore for page %u", page->id);
        return EINA_FALSE;
     }
   if (atomic_compare_exchange_strong(&restore->claim, &queued,
                                      JOB_ABANDONED))
     restore->ok = _cells_expand(restore->cells, restore->blob,
                                 restore->stored_raw, restore->cells_size);
   else if (!eina_semaphore_lock(&restore->done))
     {
        ERR("cannot wait for the restore of page %u", page->id);
        return EINA_FALSE;
     }
   _restore_finish(bs, page, restore);
   return EINA_TRUE;
}

int
backlog_store_page_fd(BacklogStore *bs, uint32_t page_id)
{
   BacklogStorePage *page;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, -1);
   if (bs->backing != BACKLOG_STORE_MEMFD)
     return -1;
   page = _page_find(bs, page_id);
   if (!page)
     return -1;
   page->idle_since = ecore_time_get();
   if ((page->state == PAGE_RESTORING) ||
       ((page->state == PAGE_COMPRESSED) && _page_is_head(bs, page)))
     return _page_reopen(bs, page) ? page->fd : -1;
   if (page->state != PAGE_COMPRESSED)
     return page->fd;
   if (!page->export_map && !_page_export(bs, page))
     return -1;
   return page->export_fd;
}

const TermSrvBacklogPage *
backlog_store_page_get(BacklogStore *bs, uint32_t page_id)
{
   BacklogStorePage *page;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, NULL);
   page = _page_find(bs, page_id);
   if (!page)
     return NULL;
   page->idle_since = ecore_time_get();
   if ((page->state == PAGE_COMPRESSED) && _page_is_head(bs, page))
     return _head_restore(bs, page) ? page->header : NULL;
   if (page->state != PAGE_COMPRESSED)
     return page->header;
   if (!page->export_map && !_page_export(bs, page))
     return NULL;
   return page->export_map;
}

size_t
backlog_store_page_map_size(BacklogStore *bs, uint32_t page_id)
{
   BacklogStorePage *page;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, 0);
   page = _page_find(bs, page_id);
   if (!page)
     return 0;
   if (page->state != PAGE_COMPRESSED)
     return page->map_size;
   return page->export_map ? page->export_size : 0;
}

Eina_Bool
backlog_store_page_exists(BacklogStore *bs, uint32_t page_id)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, EINA_FALSE);
   return _page_find(bs, page_id) != NULL;
}

uint32_t
backlog_store_page_ready_from(const BacklogStore *bs, uint32_t page_id)
{
   const BacklogStoreRestore *restore;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, 0);
   restore = _restore_find(bs, page_id);
   return restore ? restore->ready_from : 0;
}

Eina_Bool
backlog_store_page_ready(BacklogStore *bs, uint32_t page_id)
{
   BacklogStorePage *page;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, EINA_FALSE);
   page = _page_find(bs, page_id);
   return page && (page->state != PAGE_RESTORING) &&
      (page->state != PAGE_COMPRESSED || page->export_map);
}

void
backlog_store_prefetch_cb_set(BacklogStore *bs,
                              void (*cb)(void *data, uint32_t page_id),
                              void *data)
{
   EINA_SAFETY_ON_NULL_RETURN(bs);
   bs->prefetch_cb = cb;
   bs->prefetch_data = data;
}

void
backlog_store_moved_cb_set(BacklogStore *bs,
                           void (*cb)(void *data, uint32_t page_id),
                           void *data)
{
   EINA_SAFETY_ON_NULL_RETURN(bs);
   bs->moved_cb = cb;
   bs->moved_data = data;
}

static void
_rebuild_worker(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   BacklogStoreRebuild *rebuild = data;
   unsigned char *map;

   rebuild->ran = EINA_TRUE;
   if (rebuild->memfd_name[0])
     map = _memfd_map(rebuild->memfd_name, rebuild->file_size,
                      rebuild->map_size, &rebuild->fd);
   else
     map = _page_anon_map(rebuild->map_size);
   if (!map)
     return;
   if (!_page_rebuild(map, rebuild->header, rebuild->header_size,
                      rebuild->blob, rebuild->stored_raw,
                      rebuild->cells_size))
     {
        munmap(map, rebuild->map_size);
        if (rebuild->fd >= 0)
          close(rebuild->fd);
        rebuild->fd = -1;
        return;
     }
   rebuild->map = map;
}

static void
_rebuild_free(BacklogStoreRebuild *rebuild)
{
   void *waiter;

   if (rebuild->map)
     munmap(rebuild->map, rebuild->map_size);
   if (rebuild->fd >= 0)
     close(rebuild->fd);
   if (rebuild->stale)
     {
        free(rebuild->header);
        eina_binbuf_free(rebuild->blob);
     }
   EINA_LIST_FREE(rebuild->waiters, waiter)
     free(waiter);
   _rebuilds_alive--;
   free(rebuild);
}

/* What backlog_store_page_fd() would give without a rebuild */
static int
_page_fd_ready(BacklogStore *bs, uint32_t page_id)
{
   BacklogStorePage *page = _page_find(bs, page_id);

   if (!page)
     return -1;
   page->idle_since = ecore_time_get();
   if (page->state == PAGE_COMPRESSED)
     return page->export_fd;
   return page->fd;
}

/* Install the rebuilt page, unless the page got one meanwhile, was reopened
 * or is gone, then give the waiters what the page now has. Also called
 * when the worker never ran. */
static void
_rebuild_end(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   BacklogStoreRebuild *rebuild = data;
   BacklogStore *bs = rebuild->bs;
   BacklogStorePage *page;
   BacklogStoreWaiter *waiter;

   if (!bs)
     {
        _rebuild_free(rebuild);
        return;
     }
   page = _page_find(bs, rebuild->page_id);
   if (!rebuild->stale && page && (page->state == PAGE_COMPRESSED) &&
       !page->export_map && rebuild->map)
     {
        page->export_map = rebuild->map;
        page->export_size = rebuild->map_size;
        page->export_fd = rebuild->fd;
        if (rebuild->fd >= 0)
          _memfds++;
        page->idle_since = ecore_time_get();
        rebuild->map = NULL;
        rebuild->fd = -1;
     }
   else if (!rebuild->map && rebuild->ran)
     ERR("cannot rebuild page %u of '%s'", rebuild->page_id, bs->name);
   rebuild->ending = EINA_TRUE;
   /* a waiter may free the store */
   while (rebuild->bs && rebuild->waiters)
     {
        waiter = eina_list_data_get(rebuild->waiters);
        rebuild->waiters = eina_list_remove_list(rebuild->waiters,
                                                 rebuild->waiters);
        waiter->done(waiter->data, rebuild->page_id,
                     _page_fd_ready(bs, rebuild->page_id));
        free(waiter);
     }
   if (rebuild->bs)
     {
        bs->rebuilds = eina_list_remove(bs->rebuilds, rebuild);
        if ((bs->backing == BACKLOG_STORE_ANON) && bs->prefetch_cb)
          bs->prefetch_cb(bs->prefetch_data, rebuild->page_id);
     }
   _rebuild_free(rebuild);
}

/* A rebuild of the COMPRESSED page, not started yet: add its waiters
 * before ecore_thread_run(), which may end it at once. */
static BacklogStoreRebuild *
_rebuild_new(BacklogStore *bs, BacklogStorePage *page)
{
   BacklogStoreRebuild *rebuild = calloc(1, sizeof(*rebuild));

   if (!rebuild)
     return NULL;
   rebuild->bs = bs;
   rebuild->page_id = page->id;
   rebuild->blob = page->blob;
   rebuild->header = page->header;
   rebuild->stored_raw = page->stored_raw;
   rebuild->header_size = page->header_size;
   rebuild->cells_size = page->cells_size;
   rebuild->map_size = _page_used_size(bs, page->cells_size);
   rebuild->file_size = bs->geo.page_size;
   rebuild->fd = -1;
   if (bs->backing == BACKLOG_STORE_MEMFD)
     _page_memfd_name(bs, "ty-export", page->id, rebuild->memfd_name,
                      sizeof(rebuild->memfd_name));
   bs->rebuilds = eina_list_append(bs->rebuilds, rebuild);
   _rebuilds_alive++;
   return rebuild;
}

static void
_rebuild_run(BacklogStoreRebuild *rebuild)
{
   /* when the job cannot run, the cancel callback is called at once */
   ecore_thread_run(_rebuild_worker, _rebuild_end, _rebuild_end, rebuild);
}

Eina_Bool
backlog_store_page_fd_async(BacklogStore *bs, uint32_t page_id,
                            void (*done)(void *data, uint32_t page_id, int fd),
                            void *data)
{
   BacklogStoreRestore *restore = NULL;
   BacklogStoreRebuild *rebuild;
   BacklogStoreWaiter *waiter;
   BacklogStorePage *page;
   Eina_Bool started = EINA_FALSE;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(done, EINA_FALSE);
   page = _page_find(bs, page_id);
   if (!page)
     return EINA_FALSE;
   /* clients map the whole memfd: they get the head once it is complete */
   if (bs->backing == BACKLOG_STORE_MEMFD)
     {
        if (page->state == PAGE_RESTORING)
          restore = _restore_find(bs, page_id);
        else if ((page->state == PAGE_COMPRESSED) && _page_is_head(bs, page))
          {
             restore = _restore_new(bs, page);
             started = (restore != NULL);
          }
     }
   if (restore)
     {
        waiter = malloc(sizeof(*waiter));
        if (waiter)
          {
             waiter->done = done;
             waiter->data = data;
             restore->waiters = eina_list_append(restore->waiters, waiter);
             if (eina_list_last_data_get(restore->waiters) != waiter)
               {
                  free(waiter);
                  waiter = NULL;
               }
          }
        if (started)
          _restore_run(restore);
        if (!waiter)
          done(data, page_id, -1);
        return EINA_TRUE;
     }
   if ((bs->backing != BACKLOG_STORE_MEMFD) ||
       (page->state != PAGE_COMPRESSED) || page->export_map ||
       _page_is_head(bs, page))
     {
        done(data, page_id, backlog_store_page_fd(bs, page_id));
        return EINA_TRUE;
     }
   page->idle_since = ecore_time_get();
   rebuild = _rebuild_find(bs, page_id);
   if (!rebuild)
     {
        rebuild = _rebuild_new(bs, page);
        started = (rebuild != NULL);
     }
   waiter = rebuild ? malloc(sizeof(*waiter)) : NULL;
   if (waiter)
     {
        waiter->done = done;
        waiter->data = data;
        rebuild->waiters = eina_list_append(rebuild->waiters, waiter);
        if (eina_list_last_data_get(rebuild->waiters) != waiter)
          {
             free(waiter);
             waiter = NULL;
          }
     }
   if (started)
     _rebuild_run(rebuild);
   if (!waiter)
     done(data, page_id, -1);
   return EINA_TRUE;
}

Eina_Bool
backlog_store_page_prefetch(BacklogStore *bs, uint32_t page_id)
{
   BacklogStoreRebuild *rebuild;
   BacklogStorePage *page;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, EINA_FALSE);
   page = _page_find(bs, page_id);
   if (page && (page->state == PAGE_RESTORING))
     return EINA_TRUE;
   if (page && (page->state == PAGE_COMPRESSED) && _page_is_head(bs, page))
     {
        BacklogStoreRestore *restore = _restore_new(bs, page);

        if (!restore)
          return EINA_FALSE;
        _restore_run(restore);
        return EINA_TRUE;
     }
   if (!page || (bs->backing != BACKLOG_STORE_ANON) ||
       (page->state != PAGE_COMPRESSED) || page->export_map ||
       _page_is_head(bs, page))
     return EINA_FALSE;
   if (_rebuild_find(bs, page_id))
     return EINA_TRUE;
   rebuild = _rebuild_new(bs, page);
   if (!rebuild)
     return EINA_FALSE;
   _rebuild_run(rebuild);
   return EINA_TRUE;
}

void
backlog_store_hold(BacklogStore *bs, uint32_t page_id)
{
   BacklogStorePage *page;

   EINA_SAFETY_ON_NULL_RETURN(bs);
   page = _page_find_held(bs, page_id);
   if (page)
     page->refs++;
}

void
backlog_store_release(BacklogStore *bs, uint32_t page_id)
{
   BacklogStorePage *page;
   Eina_List *l;

   EINA_SAFETY_ON_NULL_RETURN(bs);
   page = _page_find_held(bs, page_id);
   if (page && page->refs > 0)
     {
        page->refs--;
        page->idle_since = ecore_time_get();
        return;
     }
   if (page)
     return;
   EINA_LIST_FOREACH(bs->detached, l, page)
     {
        if (page->id != page_id)
          continue;
        /* a view lets go of the pages it held once they are evicted */
        if (--page->refs == 0)
          {
             bs->detached = eina_list_remove_list(bs->detached, l);
             if (!_page_recycle(bs, page))
               _page_close(bs, page);
             free(page);
          }
        return;
     }
}

static Eina_Bool
_page_worth_compressing(size_t cells_size, const Eina_Binbuf *blob)
{
   size_t len = eina_binbuf_length_get(blob);

   return (len <= COMPRESS_RATIO_MAX * cells_size) &&
      (_page_gain(cells_size, len) >= (ssize_t)COMPRESS_GAIN_MIN);
}

/* Safe to call from any thread. */
static Eina_Binbuf *
_cells_copy(const TermSrvCell *cells, size_t size)
{
   unsigned char *copy;
   Eina_Binbuf *raw;

   if (size == 0)
     return eina_binbuf_new();
   copy = malloc(size);
   if (!copy)
     return NULL;
   memcpy(copy, cells, size);
   raw = eina_binbuf_manage_new(copy, size, EINA_FALSE);
   if (!raw)
     free(copy);
   return raw;
}

static void
_job_worker(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   BacklogStoreJob *job = data;
   int queued = JOB_QUEUED;

   if (!atomic_compare_exchange_strong(&job->claim, &queued, JOB_RUNNING))
     return;
#if defined(BINARY_TYTEST)
   atomic_store(&_test_job_running, 1);
   if (_test_job_hold)
     eina_semaphore_lock(_test_job_hold);
#endif
   if (job->copy_only)
     job->poor = EINA_TRUE;
   else
     {
        job->blob = backlog_compress(job->cells, job->cells_size);
        job->poor = job->blob &&
           !_page_worth_compressing(job->cells_size, job->blob);
     }
   if (job->poor && job->pressure)
     job->raw = _cells_copy(job->cells, job->cells_size);
   eina_semaphore_release(&job->done, 1);
}

static void
_job_free(BacklogStoreJob *job)
{
   _jobs_alive--;
   eina_semaphore_free(&job->done);
   if (job->orphan_map)
     munmap(job->orphan_map, job->orphan_size);
   if (job->blob)
     eina_binbuf_free(job->blob);
   if (job->raw)
     eina_binbuf_free(job->raw);
   free(job);
}

static void
_job_end(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   BacklogStoreJob *job = data;
   BacklogStore *bs = job->bs;

   if (bs)
     {
        BacklogStorePage *page = _page_find(bs, job->page_id);

        bs->jobs = eina_list_remove(bs->jobs, job);
        /* the head was appended to meanwhile: the blob is stale */
        if (page && (page->state == PAGE_COMPRESSING) && job->discarded)
          page->state = PAGE_RAW;
        else if (page && page->state == PAGE_COMPRESSING)
          {
             page->state = PAGE_RAW;
             if (job->poor)
               {
                  if (!page->compress_poor)
                    {
                       page->compress_poor = EINA_TRUE;
                       page->attempts = 0;
                    }
                  if (job->pressure && (page->refs == 0) &&
                      _fds_over_budget())
                    {
                       if (job->raw && _page_compressed_set(page, job->raw))
                         {
                            job->raw = NULL;
                            page->stored_raw = EINA_TRUE;
                         }
                       else
                         page->attempts++;
                    }
               }
             else if (!job->blob)
               page->attempts++;
             /* a client got the page meanwhile: it needs the mapping */
             else if (page->refs == 0)
               {
                  if (_page_compressed_set(page, job->blob))
                    job->blob = NULL;
                  else
                    page->attempts++;
               }
             if (page->state == PAGE_RAW)
               _page_tail_drop(page);
          }
        _evict(bs);
     }
   _job_free(job);
   _fds_relieve();
}

/* Also called by ecore_thread_run() itself when it cannot start the job,
 * and at ecore shutdown, when the worker never ran. */
static void
_job_cancel(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   BacklogStoreJob *job = data;
   BacklogStore *bs = job->bs;

   if (bs)
     {
        BacklogStorePage *page = _page_find(bs, job->page_id);

        bs->jobs = eina_list_remove(bs->jobs, job);
        if (page && page->state == PAGE_COMPRESSING)
          {
             page->state = PAGE_RAW;
             page->attempts++;
             _page_tail_drop(page);
          }
     }
   _job_free(job);
}

/* Start compressing page, or under pressure copying it if compression is
 * known not to help. The head is compressed but for its newest entry,
 * which is copied aside. Returns whether the job was started. */
static Eina_Bool
_job_start(BacklogStore *bs, BacklogStorePage *page, Eina_Bool pressure)
{
   BacklogStoreJob *job;
   const TermSrvCell *cells = _page_cells(page->header, page->header_size);
   uint32_t job_page_id = page->id;
   size_t tail_size = 0, blob_cells_size;

   if (_page_is_head(bs, page))
     {
        page->cells_size = (size_t)bs->head_cells * sizeof(TermSrvCell);
        tail_size = page->widths[page->entries - 1] * sizeof(TermSrvCell);
     }
   blob_cells_size = page->cells_size - tail_size;
   /* even a blob of nothing could not free enough */
   if (!page->compress_poor &&
       (_page_gain(blob_cells_size, 0) < (ssize_t)COMPRESS_GAIN_MIN))
     {
        page->compress_poor = EINA_TRUE;
        page->attempts = 0;
     }
   if (page->compress_poor && !pressure)
     return EINA_FALSE;
   job = calloc(1, sizeof(*job));
   if (!job || !eina_semaphore_new(&job->done, 0))
     {
        free(job);
        page->attempts++;
        return EINA_FALSE;
     }
   if (_page_is_head(bs, page))
     {
        /* never NULL, even for an empty entry: it tells a head that keeps
         * its newest entry aside */
        page->tail = malloc(MAX(tail_size, sizeof(TermSrvCell)));
        if (!page->tail)
          {
             eina_semaphore_free(&job->done);
             free(job);
             page->attempts++;
             return EINA_FALSE;
          }
        memcpy(page->tail, cells + blob_cells_size / sizeof(TermSrvCell),
               tail_size);
     }
   job->bs = bs;
   job->pressure = pressure;
   job->copy_only = page->compress_poor;
   atomic_init(&job->claim, JOB_QUEUED);
   job->cells = cells;
   job->page_id = page->id;
   job->cells_size = blob_cells_size;
   page->state = PAGE_COMPRESSING;
   bs->jobs = eina_list_append(bs->jobs, job);
   _jobs_alive++;
   ecore_thread_run(_job_worker, _job_end, _job_cancel, job);
   /* when the job cannot run, the cancel callback was called already, and
    * the end of another job may have evicted pages, not this one */
   page = _page_find(bs, job_page_id);
   return page && (page->state == PAGE_COMPRESSING);
}

/* Take a COMPRESSING page back from its job, RAW. If the worker already
 * runs, this waits for it to stop reading the cells, without running the
 * main loop: its callbacks could move the pages. The job is then left to
 * end alone, as if its store were gone. Not ecore_thread_cancel(): it
 * leaves a queued job in the queue, flagged, and the worker then skips it
 * without ever posting. */
static Eina_Bool
_job_abandon(BacklogStore *bs, BacklogStorePage *page)
{
   BacklogStoreJob *job;
   Eina_List *l;
   int queued = JOB_QUEUED;

   EINA_LIST_FOREACH(bs->jobs, l, job)
     {
        if (job->page_id == page->id)
          break;
     }
   if (!job)
     {
        ERR("no compression job for page %u", page->id);
        return EINA_FALSE;
     }
   if (!atomic_compare_exchange_strong(&job->claim, &queued, JOB_ABANDONED) &&
       !eina_semaphore_lock(&job->done))
     {
        ERR("cannot wait for the compression of page %u", page->id);
        return EINA_FALSE;
     }
   job->bs = NULL;
   bs->jobs = eina_list_remove_list(bs->jobs, l);
   page->state = PAGE_RAW;
   return EINA_TRUE;
}

static BacklogStoreJob *
_job_find(BacklogStore *bs, uint32_t page_id)
{
   BacklogStoreJob *job;
   Eina_List *l;

   EINA_LIST_FOREACH(bs->jobs, l, job)
     {
        if (job->page_id == page_id)
          return job;
     }
   ERR("no compression job for page %u", page_id);
   return NULL;
}

/* An append to a head being compressed makes its job's result stale: the
 * job ends with the head RAW. The appends write after the cells the
 * worker reads, so nothing waits for it. The tail copy goes at once: the
 * newest entry may change, and the mapping holds it. */
static void
_job_discard(BacklogStore *bs, BacklogStorePage *page)
{
   BacklogStoreJob *job;

   /* only a job that was not discarded yet has a tail copy */
   if (!page->tail)
     return;
   _page_tail_drop(page);
   job = _job_find(bs, page->id);
   if (job)
     job->discarded = EINA_TRUE;
}

/* A new mapping of size bytes of the head, the old one left as it is: a
 * MEMFD head maps its memfd again, which clients keep following, an ANON
 * head copies its cells. Returns NULL on failure. */
static void *
_head_map_aside(const BacklogStore *bs, const BacklogStorePage *head,
                size_t size)
{
   void *map;

#if defined(BINARY_TYTEST)
   if (_test_fail_page)
     {
        _test_fail_page = EINA_FALSE;
        ERR("cannot map page %u of '%s' aside", head->id, bs->name);
        return NULL;
     }
#endif
   if (bs->backing == BACKLOG_STORE_MEMFD)
     {
#if defined(__linux__)
        /* an old size of 0 maps the pages of a shared mapping again, with
         * its write access: the memfd is sealed against a new one */
        map = mremap(head->header, 0, size, MREMAP_MAYMOVE);
        if (map != MAP_FAILED)
          return map;
        ERR("mremap: %s", strerror(errno));
#endif
        return NULL;
     }
   map = _page_anon_map(size);
   if (map)
     memcpy(map, head->header, head->header_size +
            (size_t)bs->head_cells * sizeof(TermSrvCell));
   return map;
}

/* Grow a head being compressed to size bytes without moving the mapping
 * that its worker reads: the head gets a new mapping, and the job the old
 * one, to unmap once it ends. If that cannot be done, this waits for the
 * worker and grows the head as usual. */
static void *
_head_grow_aside(BacklogStore *bs, BacklogStorePage *head, size_t size)
{
   BacklogStoreJob *job = _job_find(bs, head->id);
   void *map;

   if (!job || job->orphan_map)
     return _map_resize(head->header, head->map_size, size, head->fd);
   map = _head_map_aside(bs, head, size);
   if (!map)
     {
        if (!_job_abandon(bs, head))
          return NULL;
        return _map_resize(head->header, head->map_size, size, head->fd);
     }
   job->orphan_map = head->header;
   job->orphan_size = head->map_size;
   return map;
}

/* Make a sealed page writable again, to be the head, or a head RAW. A
 * COMPRESSED page takes its rebuilt page as its own, which those it was
 * handed to keep reading. This waits for zlib. */
static Eina_Bool
_page_reopen(BacklogStore *bs, BacklogStorePage *page)
{
   if (page->state == PAGE_COMPRESSING && !_job_abandon(bs, page))
     return EINA_FALSE;
   if (page->state == PAGE_RESTORING && !_restore_take_back(bs, page))
     return EINA_FALSE;
   if (page->state == PAGE_COMPRESSED)
     {
        if (_page_is_head(bs, page))
          bs->appended = EINA_TRUE;
        if (!page->export_map && !_page_export(bs, page))
          return EINA_FALSE;
        _page_rebuild_hand_over(bs, page);
        free(page->header);
        eina_binbuf_free(page->blob);
        page->blob = NULL;
        page->header = page->export_map;
        page->map_size = page->export_size;
        page->fd = page->export_fd;
        page->export_map = NULL;
        page->export_fd = -1;
        page->state = PAGE_RAW;
        page->stored_raw = EINA_FALSE;
     }
   _page_tail_drop(page);
   page->attempts = 0;
   page->compress_poor = EINA_FALSE;
   return EINA_TRUE;
}

/* The cells are in memory that clients can write: only what the tables
 * hold is given back. */
static void
_page_refs_pop(BacklogStore *bs, BacklogStorePage *page,
               const TermSrvCell *cells, uint32_t n)
{
   uint32_t i, j;

   for (i = 0; i < n; i = j)
     {
        uint16_t id = cells[i].att.link_id;

        for (j = i + 1; j < n && cells[j].att.link_id == id; j++)
          ;
        if (id)
          _links_release(bs, id, _refs_take(&page->links, id, j - i));
     }
   for (i = 0; i < n; i = j)
     {
        int id = _block_id(cells[i].codepoint);

        for (j = i + 1; j < n && _block_id(cells[j].codepoint) == id; j++)
          ;
        if (id >= 0)
          _blocks_release(bs, id, _refs_take(&page->blocks, id, j - i));
     }
}

Eina_Bool
backlog_store_pop(BacklogStore *bs)
{
   BacklogStorePage *head;
   uint32_t n;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, EINA_FALSE);
   if (!bs->count)
     return EINA_FALSE;
   head = &bs->pages[bs->count - 1];
   if ((head->state != PAGE_RAW) && !_page_reopen(bs, head))
     {
        ERR("cannot restore the head %u of '%s'", head->id, bs->name);
        return EINA_FALSE;
     }
   while (head->entries == 0)
     {
        if (bs->count == 1 || !_page_reopen(bs, head - 1))
          return EINA_FALSE;
        bs->count--;
        bs->parked++;
        head--;
        bs->head_cells = head->cells_size / sizeof(TermSrvCell);
     }
   n = head->entries - 1;
   atomic_store_explicit(&head->header->num_entries, n, memory_order_release);
   atomic_store_explicit(&_page_entry_w(bs, head->header)[n], 0,
                         memory_order_relaxed);
   atomic_fetch_add_explicit(&head->header->generation, 1,
                             memory_order_release);
   _page_refs_pop(bs, head,
                   _page_cells(head->header, head->header_size) +
                   bs->head_cells - head->widths[n], head->widths[n]);
   bs->head_cells -= head->widths[n];
   head->widths[n] = 0;
   head->entries = n;
   bs->total_entries--;
   bs->last_append_failed = EINA_FALSE;
   return EINA_TRUE;
}

/* The sealed page, or quiet head, that no client holds and that was used
 * the longest ago, among the MEMFD stores with a job to spare, that a job
 * can free the memfd of. Its store goes in *bs_out. */
static BacklogStorePage *
_fds_victim_find(BacklogStore **bs_out, uint32_t *jobs)
{
   BacklogStorePage *victim = NULL;
   BacklogStore *bs;
   const Eina_List *l;
   uint32_t i;

   *jobs = 0;
   EINA_LIST_FOREACH(_memfd_stores, l, bs)
     {
        *jobs += eina_list_count(bs->jobs);
        if (eina_list_count(bs->jobs) >= COMPRESS_JOBS_MAX)
          continue;
        for (i = 0; i < bs->count; i++)
          {
             BacklogStorePage *page = &bs->pages[i];

             if ((page->state != PAGE_RAW) || (page->refs > 0) ||
                 (page->attempts >= COMPRESS_ATTEMPTS_MAX))
               continue;
             if ((i + 1 == bs->count) &&
                 !_head_quiet(bs, page, ecore_loop_time_get()))
               continue;
             if (!victim || (page->idle_since < victim->idle_since))
               {
                  victim = page;
                  *bs_out = bs;
               }
          }
     }
   return victim;
}

/* While the MEMFD stores hold more memfds than the budget, drop the rebuilt
 * pages nobody holds, which only costs a rebuild, then start jobs on hidden
 * pages without their idle grace. A job frees the memfd of its page once it
 * ends, which starts the next one. */
static void
_fds_relieve(void)
{
   static Eina_Bool relieving = EINA_FALSE;
   BacklogStorePage *victim;
   BacklogStore *bs;
   const Eina_List *l;
   uint32_t i, jobs;

   /* a job end can run within ecore_thread_run() */
   if (!_fds_over_budget() || relieving)
     return;
   relieving = EINA_TRUE;
   EINA_LIST_FOREACH(_memfd_stores, l, bs)
     {
        for (i = 0; (i < bs->count) && _fds_over_budget(); i++)
          {
             if (bs->pages[i].refs == 0)
               _page_export_drop(&bs->pages[i]);
          }
     }
   for (;;)
     {
        victim = _fds_victim_find(&bs, &jobs);
        if (!victim || ((uint64_t)_memfds <= (uint64_t)_memfd_budget + jobs) ||
            !_job_start(bs, victim, EINA_TRUE))
          break;
     }
   relieving = EINA_FALSE;
}

void
backlog_store_fd_budget_set(uint32_t max_raw_fds)
{
   _memfd_budget = max_raw_fds;
}

uint32_t
backlog_store_raw_fds_get(void)
{
   return _memfds;
}

Eina_Bool
backlog_store_maintain(BacklogStore *bs, double now)
{
   Eina_Bool pending = EINA_FALSE;
   uint32_t i;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, EINA_FALSE);
   if (bs->appended)
     {
        bs->last_append = now;
        bs->appended = EINA_FALSE;
        /* what was not worth compressing may be once it grew */
        if (bs->count)
          {
             bs->pages[bs->count - 1].compress_poor = EINA_FALSE;
             bs->pages[bs->count - 1].attempts = 0;
          }
     }
   _fds_relieve();
   for (i = 0; i < bs->count; i++)
     {
        BacklogStorePage *page = &bs->pages[i];

        if (!page->export_map || page->refs > 0)
          continue;
        if (now - page->idle_since >= EXPORT_STALE_SECONDS)
          _page_export_drop(page);
        else
          pending = EINA_TRUE;
     }
   for (i = 0; i < bs->count; i++)
     {
        BacklogStorePage *page = &bs->pages[i];

        if (page->state != PAGE_RAW || page->refs > 0 ||
            page->compress_poor || page->attempts >= COMPRESS_ATTEMPTS_MAX)
          continue;
        if ((i + 1 == bs->count) && !_head_quiet(bs, page, now))
          {
             if (page->entries > 1)
               pending = EINA_TRUE;
             continue;
          }
        if ((eina_list_count(bs->jobs) < COMPRESS_JOBS_MAX) &&
            (now - page->idle_since >= COMPRESS_IDLE_SECONDS))
          _job_start(bs, page, EINA_FALSE);
        else
          pending = EINA_TRUE;
     }
   return pending || bs->jobs || bs->rebuilds;
}

uint32_t
backlog_store_map_write(BacklogStore *bs, uint32_t first, uint32_t count,
                        void *buf, uint32_t bufsz)
{
   TermSrvMsgBacklogMapReq echo = { .first_page_id = first, .count = 0 };
   uint64_t page_id, end;
   uint32_t off = sizeof(echo);

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, 0);
   EINA_SAFETY_ON_NULL_RETURN_VAL(buf, 0);
   if (bufsz < sizeof(echo))
     return 0;

   page_id = MAX(first, bs->first_id);
   end = MIN((uint64_t)first + count, (uint64_t)bs->first_id + bs->count);
   if (page_id < end)
     echo.first_page_id = page_id;
   for (; page_id < end; page_id++)
     {
        const BacklogStorePage *page = &bs->pages[page_id - bs->first_id];

        if (termsrv_backlog_map_page_append(buf, bufsz, &off, page_id,
                                            page->entries,
                                            (const _Atomic uint32_t *)
                                            page->widths) < 0)
          break;
        echo.count++;
     }
   memcpy(buf, &echo, sizeof(echo));
   return off;
}

#if defined(BINARY_TYTEST)
#include <assert.h>
#include <sys/stat.h>

static void
_test_row_fill(Termcell *cells, int w, Eina_Unicode first)
{
   int i;

   memset(cells, 0, w * sizeof(Termcell));
   for (i = 0; i < w; i++)
     cells[i].codepoint = first + i;
}

/* 4096 entries of scrollback make pages of 256 entries */
#define _TEST_ENTRIES    256u
#define _TEST_SCROLLBACK 4096u

static const uint32_t *
_test_off(const TermSrvBacklogPage *page)
{
   return termsrv_backlog_entry_off((TermSrvBacklogPage *)page);
}

static _Atomic uint32_t *
_test_w(const TermSrvBacklogPage *page)
{
   return termsrv_backlog_entry_w((TermSrvBacklogPage *)page,
                                  page->entries_per_page);
}

/* Test: the geometry of the pages follows the scrollback and the system
 * page size. */
int
tytest_backlog_store_geometry(void)
{
   const struct
   {
      uint32_t scrollback;
      size_t   sys_page_size;
      uint32_t entries_per_page, max_entries, header_size;
   } cases[] = {
      { 2000, 4096, 128, 2048, 4096 },
      { 10000, 4096, 1024, 10240, 12288 },
      { 100, 4096, 64, 128, 4096 },
      { 1000000, 4096, 4096, 1003520, 36864 },
      { 1000000, 16384, 4096, 1003520, 49152 },
      { 1, 4096, 64, 64, 4096 },
      { 0, 4096, 64, 64, 4096 },
      { UINT32_MAX, 4096, 4096, UINT32_MAX - (UINT32_MAX % 4096), 36864 },
   };
   unsigned int i;

   for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
     {
        BacklogStoreGeometry geo;

        backlog_store_geometry_get(cases[i].scrollback, cases[i].sys_page_size,
                                   &geo);
        assert(geo.entries_per_page == cases[i].entries_per_page);
        assert(geo.max_entries == cases[i].max_entries);
        assert(geo.header_size == cases[i].header_size);
        assert(geo.page_size == termsrv_backlog_page_size(geo.header_size));
        assert(geo.header_size >= sizeof(TermSrvBacklogPage) +
               2 * sizeof(uint32_t) * geo.entries_per_page);
     }
   return 0;
}

/* A store of pages of _TEST_ENTRIES entries that evicts at max_entries,
 * which the geometry would round up to whole pages. */
static BacklogStore *
_test_store_new(BacklogStoreBacking backing, uint32_t max_entries)
{
   BacklogStore *bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);

   assert(bs);
   assert(bs->geo.entries_per_page == _TEST_ENTRIES);
   bs->geo.max_entries = max_entries;
   return bs;
}

typedef void (*Test_Backing_Cb)(BacklogStoreBacking backing);

/* Each test frees its stores: no memfd is left counted. */
static void
_test_backings_run(Test_Backing_Cb cb)
{
   cb(BACKLOG_STORE_ANON);
   assert(backlog_store_raw_fds_get() == 0);
#if defined(__linux__)
   cb(BACKLOG_STORE_MEMFD);
   assert(backlog_store_raw_fds_get() == 0);
#endif
}

/* The page as a reader of the store sees it: the mapping the store hands
 * out, or for MEMFD a client's own mapping of the memfd. */
static const TermSrvBacklogPage *
_test_page_map(BacklogStore *bs, uint32_t page_id)
{
   const TermSrvBacklogPage *page;
   int fd = backlog_store_page_fd(bs, page_id);

   if (bs->backing == BACKLOG_STORE_ANON)
     {
        assert(fd == -1);
        page = backlog_store_page_get(bs, page_id);
        assert(page);
     }
   else
     {
        assert(fd >= 0);
        page = mmap(NULL, bs->geo.page_size, PROT_READ, MAP_SHARED,
                    fd, 0);
        assert(page != MAP_FAILED);
     }
   assert(page->magic == TERMSRV_BACKLOG_MAGIC);
   assert(page->version == TERMSRV_BACKLOG_VERSION);
   assert(page->page_id == page_id);
   return page;
}

static const TermSrvCell *
_test_page_cells(const TermSrvBacklogPage *page)
{
   return (const TermSrvCell *)
      ((const unsigned char *)page + page->header_size);
}

static void
_test_page_unmap(const BacklogStore *bs, const TermSrvBacklogPage *page)
{
   if (bs->backing == BACKLOG_STORE_MEMFD)
     munmap((void *)page, bs->geo.page_size);
}

/* Test: entries fill pages of _TEST_ENTRIES, a row that
 * extends grows the last entry in place, and a client mapping the head
 * follows it live. A page also seals on TERMSRV_BACKLOG_PAGE_SEAL_CELLS,
 * an entry stops growing at TERMSRV_BACKLOG_ENTRY_MAX_CELLS, and extends
 * with nothing to extend starts an entry. */
static void
_test_pages(BacklogStoreBacking backing)
{
   const TermSrvBacklogPage *page;
   const TermSrvCell *page_cells;
   BacklogStore *bs;
   Termcell row[10], *big;
   uint32_t i, last;

   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   assert(backlog_store_count(bs) == 0);
   for (i = 0; i < 600; i++)
     {
        _test_row_fill(row, 1, i);
        assert(backlog_store_append(bs, row, 1, EINA_FALSE, EINA_TRUE, NULL));
     }
   assert(backlog_store_count(bs) == 3);
   assert(backlog_store_first_id(bs) == 0);
   page = _test_page_map(bs, 2);
   assert(atomic_load(&page->num_entries) == 600 - 2 * 256);

   for (i = 0; i < 3; i++)
     {
        _test_row_fill(row, 10, 'a' + 10 * i);
        assert(backlog_store_append(bs, row, 10, i > 0, EINA_TRUE, NULL));
     }
   assert(backlog_store_count(bs) == 3);
   assert(atomic_load(&page->num_entries) == 600 - 2 * 256 + 1);
   last = atomic_load(&page->num_entries) - 1;
   assert(_test_off(page)[last] == 600 - 2 * 256);
   assert(atomic_load(&_test_w(page)[last]) == 30);
   assert(atomic_load(&_test_w(page)[last - 1]) == 1);
   page_cells = _test_page_cells(page);
   assert(page_cells[_test_off(page)[last - 1]].codepoint == 599);
   for (i = 0; i < 30; i++)
     assert(page_cells[_test_off(page)[last] + i].codepoint == 'a' + i);
   _test_page_unmap(bs, page);

   /* what the header of the head says does not steer the store, which
    * only ever stores to it */
   if (backing == BACKLOG_STORE_MEMFD)
     {
        TermSrvBacklogPage *rw = _page_find(bs, 2)->header;

        atomic_store(&rw->num_entries, 0x7fffffff);
        atomic_store(&_test_w(rw)[last], 0xffffffff);
        _test_row_fill(row, 10, 'a');
        assert(backlog_store_append(bs, row, 10, EINA_TRUE, EINA_TRUE, NULL));
        assert(atomic_load(&_test_w(rw)[last]) == 40);
        assert(backlog_store_append(bs, row, 10, EINA_FALSE, EINA_TRUE, NULL));
        assert(atomic_load(&rw->num_entries) == last + 2);
     }

   assert(backlog_store_page_fd(bs, 3) < 0);
   assert(!backlog_store_page_get(bs, 3));
   assert(backlog_store_page_exists(bs, 2));
   assert(!backlog_store_page_exists(bs, 3));
   backlog_store_hold(bs, 3);
   backlog_store_release(bs, 3);
   backlog_store_free(bs);

   big = calloc(TERMSRV_BACKLOG_ENTRY_MAX_CELLS, sizeof(Termcell));
   assert(big);
   big[0].codepoint = 'x';
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   assert(backlog_store_append(bs, big, TERMSRV_BACKLOG_ENTRY_MAX_CELLS - 5,
                               EINA_TRUE, EINA_TRUE, NULL));
   _test_row_fill(row, 10, 'a');
   assert(backlog_store_append(bs, row, 10, EINA_TRUE, EINA_TRUE, NULL));
   page = _test_page_map(bs, 0);
   assert(atomic_load(&page->num_entries) == 1);
   assert(atomic_load(&_test_w(page)[0]) == TERMSRV_BACKLOG_ENTRY_MAX_CELLS);
   page_cells = _test_page_cells(page);
   assert(page_cells[0].codepoint == 'x');
   assert(page_cells[TERMSRV_BACKLOG_ENTRY_MAX_CELLS - 1].codepoint == 'e');
   _test_page_unmap(bs, page);

   assert(backlog_store_append(bs, row, 1, EINA_FALSE, EINA_TRUE, NULL));
   assert(backlog_store_count(bs) == 2);
   page = _test_page_map(bs, 1);
   assert(atomic_load(&page->num_entries) == 1);
   assert(_test_off(page)[0] == 0);
   assert(_test_page_cells(page)[0].codepoint == 'a');
   _test_page_unmap(bs, page);
   backlog_store_free(bs);
   free(big);
}

int
tytest_backlog_store_pages(void)
{
   _test_backings_run(_test_pages);
   return 0;
}

/* Test: the oldest pages go once the newer ones hold max_entries, held or
 * not, and a client that got a page's memfd before can still read it. */
static void
_test_evict(BacklogStoreBacking backing)
{
   const TermSrvBacklogPage *page;
   BacklogStore *bs;
   Termcell row[1];
   uint32_t i, kept = 0, buf[64];
   TermSrvMsgBacklogMapReq *echo = (TermSrvMsgBacklogMapReq *)buf;
   int page0_fd = -1;

   bs = _test_store_new(backing, 300);
   assert(bs);
   _test_row_fill(row, 1, 0);
   assert(backlog_store_append(bs, row, 1, EINA_FALSE, EINA_TRUE, NULL));
   if (backing == BACKLOG_STORE_MEMFD)
     {
        page0_fd = dup(backlog_store_page_fd(bs, 0));
        assert(page0_fd >= 0);
     }
   backlog_store_hold(bs, 0);
   for (i = 1; i < 1000; i++)
     {
        _test_row_fill(row, 1, i);
        assert(backlog_store_append(bs, row, 1, EINA_FALSE, EINA_TRUE, NULL));
     }

   assert(backlog_store_first_id(bs) > 0);
   assert(backlog_store_page_fd(bs, 0) < 0);
   assert(!backlog_store_page_get(bs, 0));
   for (i = 0; i < backlog_store_count(bs); i++)
     {
        page = _test_page_map(bs, backlog_store_first_id(bs) + i);
        kept += atomic_load(&page->num_entries);
        _test_page_unmap(bs, page);
     }
   assert(kept >= 300 && kept < 300 + _TEST_ENTRIES);
   backlog_store_release(bs, 0);

   assert(backlog_store_map_write(bs, 0, 100, buf, sizeof(buf)) >=
          sizeof(*echo));
   assert(echo->first_page_id == backlog_store_first_id(bs));

   if (backing == BACKLOG_STORE_MEMFD)
     {
        page = mmap(NULL, bs->geo.page_size, PROT_READ, MAP_SHARED,
                    page0_fd, 0);
        assert(page != MAP_FAILED);
        assert(page->magic == TERMSRV_BACKLOG_MAGIC && page->page_id == 0);
        assert(atomic_load(&page->num_entries) ==
               _TEST_ENTRIES);
        assert(_test_page_cells(page)[_TEST_ENTRIES - 1]
               .codepoint == _TEST_ENTRIES - 1);
        _test_page_unmap(bs, page);
        close(page0_fd);
     }
   backlog_store_free(bs);
}

int
tytest_backlog_store_evict(void)
{
   _test_backings_run(_test_evict);
   return 0;
}

static uint32_t
_test_map_width(uint32_t page_id, uint32_t entry)
{
   return (page_id * _TEST_ENTRIES + entry) % 7;
}

/* Test: backlog_store_map_write() lists the widths of the pages asked for
 * that exist, as many as fit, and echoes the range it covers. */
static void
_test_map(BacklogStoreBacking backing)
{
   static uint32_t buf[TERMSRV_MAX_MSG_PAYLOAD / sizeof(uint32_t)];
   TermSrvMsgBacklogMapReq *echo = (TermSrvMsgBacklogMapReq *)buf;
   const uint32_t *widths;
   BacklogStore *bs;
   Termcell row[7];
   uint32_t i, j, len, off, page_id, num_entries, two_pages;

   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   _test_row_fill(row, 7, 'a');
   for (i = 0; i < 600; i++)
     assert(backlog_store_append(bs, row, i % 7, EINA_FALSE, EINA_TRUE, NULL));
   assert(backlog_store_count(bs) == 3);
   atomic_store(&_page_entry_w(bs, bs->pages[0].header)[1], 0x0badf00du);

   len = backlog_store_map_write(bs, 0, 100, buf, sizeof(buf));
   assert(echo->first_page_id == 0 && echo->count == 3);
   off = sizeof(*echo);
   for (i = 0; i < 3; i++)
     {
        assert(termsrv_backlog_map_page_next(buf, len, &off, &page_id,
                                             &num_entries, &widths) == 1);
        assert(page_id == i);
        assert(num_entries == (i < 2 ? _TEST_ENTRIES :
                               600 - 2 * _TEST_ENTRIES));
        for (j = 0; j < num_entries; j++)
          assert(widths[j] == _test_map_width(i, j));
     }
   assert(termsrv_backlog_map_page_next(buf, len, &off, &page_id,
                                        &num_entries, &widths) == 0);

   two_pages = sizeof(*echo) +
      2 * (2 + _TEST_ENTRIES) * sizeof(uint32_t);
   len = backlog_store_map_write(bs, 0, 3, buf, two_pages + 4);
   assert(len == two_pages);
   assert(echo->first_page_id == 0 && echo->count == 2);

   len = backlog_store_map_write(bs, 1, UINT32_MAX, buf, sizeof(buf));
   assert(echo->first_page_id == 1 && echo->count == 2);
   off = sizeof(*echo);
   assert(termsrv_backlog_map_page_next(buf, len, &off, &page_id,
                                        &num_entries, &widths) == 1);
   assert(page_id == 1);

   len = backlog_store_map_write(bs, 3, 5, buf, sizeof(buf));
   assert(len == sizeof(*echo) && echo->count == 0);
   len = backlog_store_map_write(bs, 0, 0, buf, sizeof(buf));
   assert(len == sizeof(*echo) && echo->count == 0);
   assert(backlog_store_map_write(bs, 0, 3, buf, sizeof(*echo) - 1) == 0);
   backlog_store_free(bs);
}

int
tytest_backlog_store_map(void)
{
   _test_backings_run(_test_map);
   return 0;
}
typedef struct
{
   BacklogStore *bs;
   Eina_Bool     timed_out;
} Test_Wait;

static Eina_Bool
_test_jobs_poll_cb(void *data)
{
   Test_Wait *wait = data;

   if (wait->bs ? eina_list_count(wait->bs->jobs) == 0 : _jobs_alive == 0)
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

/* Run the main loop until no compression job of bs is left, or of any
 * store, freed ones included, if bs is NULL. */
static void
_test_jobs_wait(BacklogStore *bs)
{
   Test_Wait wait = { bs, EINA_FALSE };
   Ecore_Timer *poll = ecore_timer_add(0.005, _test_jobs_poll_cb, &wait);
   Ecore_Timer *timeout = ecore_timer_add(20.0, _test_timeout_cb, &wait);

   ecore_main_loop_begin();
   assert(!wait.timed_out);
   ecore_timer_del(poll);
   ecore_timer_del(timeout);
}

static Eina_Bool
_test_restores_poll_cb(void *data)
{
   Test_Wait *wait = data;

   if (wait->bs ? !wait->bs->restores : _restores_alive == 0)
     ecore_main_loop_quit();
   return ECORE_CALLBACK_RENEW;
}

/* Run the main loop until no restore of bs is left, or of any store, freed
 * ones included, if bs is NULL. */
static void
_test_restores_wait(BacklogStore *bs)
{
   Test_Wait wait = { bs, EINA_FALSE };
   Ecore_Timer *poll = ecore_timer_add(0.005, _test_restores_poll_cb, &wait);
   Ecore_Timer *timeout = ecore_timer_add(20.0, _test_timeout_cb, &wait);

   ecore_main_loop_begin();
   assert(!wait.timed_out);
   ecore_timer_del(poll);
   ecore_timer_del(timeout);
}

#define TEST_ROW_W 8

static void
_test_pages_fill(BacklogStore *bs, uint32_t first, uint32_t count)
{
   Termcell row[TEST_ROW_W];
   uint32_t i;

   for (i = first; i < first + count; i++)
     {
        _test_row_fill(row, TEST_ROW_W, 'a' + i % 26);
        assert(backlog_store_append(bs, row, TEST_ROW_W, EINA_FALSE, EINA_TRUE, NULL));
     }
}

/* Compare page, of page_id, with the rows _test_pages_fill() stored. */
static void
_test_page_rows_check(const TermSrvBacklogPage *page, uint32_t page_id)
{
   const TermSrvCell *cells = _test_page_cells(page);
   uint32_t i, j, n = atomic_load(&page->num_entries);
   Termcell row[TEST_ROW_W];

   assert(n > 0);
   for (i = 0; i < n; i++)
     {
        uint32_t entry = page_id * _TEST_ENTRIES + i;

        _test_row_fill(row, TEST_ROW_W, 'a' + entry % 26);
        assert(atomic_load(&_test_w(page)[i]) == TEST_ROW_W);
        assert(_test_off(page)[i] == i * TEST_ROW_W);
        for (j = 0; j < TEST_ROW_W; j++)
          assert(!memcmp(&cells[_test_off(page)[i] + j], &row[j],
                         sizeof(row[j])));
     }
}

/* Compare page_id as a client would read it with the rows
 * _test_pages_fill() stored. */
static void
_test_page_check(BacklogStore *bs, uint32_t page_id)
{
   const TermSrvBacklogPage *page = _test_page_map(bs, page_id);

   _test_page_rows_check(page, page_id);
   _test_page_unmap(bs, page);
}

/* Test: the sealed pages that nobody holds are compressed on threads once
 * idle for 5 seconds and come back byte for byte, a held page is not
 * compressed, a page asked for meanwhile keeps its memfd, the rebuilt
 * memfd outlives the cache and a client holding it, a page being
 * compressed is not evicted before its job ends, and the store can be
 * freed with jobs in flight. */
static void
_test_compress(BacklogStoreBacking backing)
{
   BacklogStore *bs;
   BacklogStorePage *page;
   const TermSrvBacklogPage *client_page, *rebuilt, *raw;
   Termcell *big;
   uint32_t i;
   unsigned int jobs_alive;
   double now;
   int fd, client_fd = -1, raw_fd;

   ecore_init();
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   _test_pages_fill(bs, 0, 600);
   assert(backlog_store_count(bs) == 3);
   now = ecore_time_get();

   backlog_store_maintain(bs, now + 1.0);
   assert(eina_list_count(bs->jobs) == 0);
   backlog_store_maintain(bs, now + 6.0);
   assert(eina_list_count(bs->jobs) == 2);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   assert(_page_find(bs, 1)->state == PAGE_COMPRESSED);
   assert(_page_find(bs, 2)->state == PAGE_RAW);
   backlog_store_maintain(bs, now + 600.0);
   assert(eina_list_count(bs->jobs) == 0);
   assert(_page_find(bs, 2)->state == PAGE_RAW);

   assert(!_page_find(bs, 0)->export_map);
   _test_page_check(bs, 0);
   _test_page_check(bs, 1);
   rebuilt = backlog_store_page_get(bs, 0);
   assert(rebuilt && rebuilt == _page_find(bs, 0)->export_map);
   assert(backlog_store_page_get(bs, 0) == rebuilt);
   fd = backlog_store_page_fd(bs, 0);
   assert(fd == _page_find(bs, 0)->export_fd);
   assert(backlog_store_page_fd(bs, 0) == fd);
   if (backing == BACKLOG_STORE_MEMFD)
     {
        client_fd = dup(fd);
        assert(client_fd >= 0);
     }
   else
     assert(fd == -1);
   backlog_store_hold(bs, 0);
   backlog_store_maintain(bs, ecore_time_get() + 600.0);
   assert(_page_find(bs, 0)->export_map == rebuilt);
   backlog_store_release(bs, 0);
   backlog_store_maintain(bs, ecore_time_get() + 30.0);
   assert(_page_find(bs, 0)->export_map == rebuilt);
   backlog_store_maintain(bs, ecore_time_get() + 600.0);
   assert(!_page_find(bs, 0)->export_map);
   assert(_page_find(bs, 0)->export_fd < 0);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   if (backing == BACKLOG_STORE_MEMFD)
     {
        client_page = mmap(NULL, bs->geo.page_size, PROT_READ,
                           MAP_SHARED, client_fd, 0);
        assert(client_page != MAP_FAILED);
        assert(client_page->page_id == 0);
        munmap((void *)client_page, bs->geo.page_size);
        close(client_fd);
     }
   _test_page_check(bs, 0);
   backlog_store_free(bs);

   /* a held page stays raw */
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   _test_pages_fill(bs, 0, 600);
   backlog_store_hold(bs, 0);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   assert(eina_list_count(bs->jobs) == 1);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(_page_find(bs, 1)->state == PAGE_COMPRESSED);

   /* a page that a client takes while it is compressed stays raw */
   backlog_store_release(bs, 0);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   page = _page_find(bs, 0);
   assert(page->state == PAGE_COMPRESSING);
   raw = backlog_store_page_get(bs, 0);
   assert(raw == page->header);
   raw_fd = backlog_store_page_fd(bs, 0);
   assert(raw_fd == page->fd);
   backlog_store_hold(bs, 0);
   _test_jobs_wait(bs);
   page = _page_find(bs, 0);
   assert(page->state == PAGE_RAW && page->fd == raw_fd);
   assert(page->header == raw);
   assert(page->attempts == 0);
   _test_page_check(bs, 0);
   backlog_store_free(bs);

   /* the oldest page is not evicted while it is compressed */
   bs = _test_store_new(backing, 300);
   assert(bs);
   _test_pages_fill(bs, 0, 300);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSING);
   _test_pages_fill(bs, 300, 300);
   assert(backlog_store_first_id(bs) == 0);
   _test_jobs_wait(bs);
   assert(backlog_store_first_id(bs) == 1);
   assert(backlog_store_page_fd(bs, 0) < 0);
   assert(!backlog_store_page_get(bs, 0));
   backlog_store_free(bs);

   /* the end of a job finds its store gone, while the worker may still be
    * reading the page: sealed pages that take a while to compress */
   big = calloc(TERMSRV_BACKLOG_PAGE_SEAL_CELLS, sizeof(Termcell));
   assert(big);
   for (i = 0; i < TERMSRV_BACKLOG_PAGE_SEAL_CELLS; i++)
     big[i].codepoint = 'a' + i % 26;
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   for (i = 0; i < 3; i++)
     assert(backlog_store_append(bs, big, TERMSRV_BACKLOG_PAGE_SEAL_CELLS,
                                 EINA_FALSE, EINA_TRUE, NULL));
   assert(backlog_store_count(bs) == 3);
   jobs_alive = _jobs_alive;
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   assert(eina_list_count(bs->jobs) == 2);
   /* the jobs end in the main loop, which has not run yet */
   assert(_jobs_alive == jobs_alive + 2);
   backlog_store_free(bs);
   free(big);
   _test_jobs_wait(NULL);
   ecore_shutdown();
}

int
tytest_backlog_store_compress(void)
{
   _test_backings_run(_test_compress);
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
_test_varying_check(BacklogStore *bs, uint32_t page_id)
{
   const TermSrvBacklogPage *page = _test_page_map(bs, page_id);
   const TermSrvCell *cells = _test_page_cells(page);
   Termcell row[70];
   uint32_t i, off = 0, n = atomic_load(&page->num_entries);

   assert(n == _TEST_ENTRIES);
   for (i = 0; i < n; i++)
     {
        uint32_t entry = page_id * _TEST_ENTRIES + i;
        uint32_t w = _test_varying_w(entry);

        _test_row_fill(row, w, 'a' + entry % 26);
        assert(_test_off(page)[i] == off);
        assert(atomic_load(&_test_w(page)[i]) == w);
        assert(!memcmp(&cells[off], row, w * sizeof(Termcell)));
        off += w;
     }
   _test_page_unmap(bs, page);
}

/* Test: pages that compression cannot help are left alone for good. */
static void
_test_compress_skip(BacklogStoreBacking backing)
{
   BacklogStore *bs;
   Termcell row[TEST_ROW_W];
   uint32_t i, seed = 12345;

   ecore_init();
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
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
        assert(backlog_store_append(bs, row, TEST_ROW_W, EINA_FALSE, EINA_TRUE, NULL));
     }
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   assert(eina_list_count(bs->jobs) == 1);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(_page_find(bs, 0)->compress_poor);
   backlog_store_maintain(bs, ecore_time_get() + 600.0);
   assert(eina_list_count(bs->jobs) == 0);
   backlog_store_free(bs);

   /* pages too small to free memory, and pages without any cell */
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   for (i = 0; i < 256; i++)
     assert(backlog_store_append(bs, NULL, 0, EINA_FALSE, EINA_TRUE, NULL));
   _test_row_fill(row, 1, 'a');
   for (i = 0; i < 257; i++)
     assert(backlog_store_append(bs, row, 1, EINA_FALSE, EINA_TRUE, NULL));
   assert(backlog_store_count(bs) == 3);
   assert(_page_find(bs, 0)->cells_size == 0);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   assert(eina_list_count(bs->jobs) == 0);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(_page_find(bs, 0)->compress_poor);
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   assert(_page_find(bs, 1)->compress_poor);
   backlog_store_free(bs);
   ecore_shutdown();
}

int
tytest_backlog_store_compress_skip(void)
{
   _test_backings_run(_test_compress_skip);
   return 0;
}

/* Test: a rebuilt page has the entries it had, of any width. */
static void
_test_compress_widths(BacklogStoreBacking backing)
{
   BacklogStore *bs;
   Termcell row[70];
   uint32_t i;

   ecore_init();
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   for (i = 0; i < 600; i++)
     {
        uint32_t w = _test_varying_w(i);

        _test_row_fill(row, w, 'a' + i % 26);
        assert(backlog_store_append(bs, row, w, EINA_FALSE, EINA_TRUE, NULL));
     }
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   assert(_page_find(bs, 1)->state == PAGE_COMPRESSED);
   _test_varying_check(bs, 0);
   _test_varying_check(bs, 1);
   backlog_store_free(bs);
   ecore_shutdown();
}

int
tytest_backlog_store_compress_widths(void)
{
   _test_backings_run(_test_compress_widths);
   return 0;
}
#if defined(__linux__)
static unsigned int
_test_fd_count(void)
{
   Eina_Iterator *it = eina_file_ls("/proc/self/fd");
   Eina_Stringshare *path;
   unsigned int count = 0;

   assert(it);
   EINA_ITERATOR_FOREACH(it, path)
     {
        count++;
        eina_stringshare_del(path);
     }
   eina_iterator_free(it);
   return count;
}

/* Whether one mapping of the process covers [addr, addr + size). Once that
 * range is unmapped, a new mapping could only cover it all by chance if it
 * were at least as large. */
static Eina_Bool
_test_range_mapped(const void *addr, size_t size)
{
   FILE *maps = fopen("/proc/self/maps", "r");
   unsigned long start, end;
   char line[512];
   Eina_Bool found = EINA_FALSE;

   assert(maps);
   while (!found && fgets(line, sizeof(line), maps))
     {
        if (sscanf(line, "%lx-%lx", &start, &end) == 2 &&
            (uintptr_t)addr >= start && (uintptr_t)addr + size <= end)
          found = EINA_TRUE;
     }
   fclose(maps);
   return found;
}
#endif

#define TEST_ANON_ROW_W 80

static void
_test_anon_page_check(const TermSrvBacklogPage *page, uint32_t first_entry)
{
   const TermSrvCell *cells = _test_page_cells(page);
   Termcell row[TEST_ANON_ROW_W];
   uint32_t i, n = atomic_load(&page->num_entries);

   assert(n == _TEST_ENTRIES);
   for (i = 0; i < n; i++)
     {
        _test_row_fill(row, TEST_ANON_ROW_W,
                       (first_entry + i) * TEST_ANON_ROW_W);
        assert(_test_off(page)[i] == i * TEST_ANON_ROW_W);
        assert(atomic_load(&_test_w(page)[i]) == TEST_ANON_ROW_W);
        assert(!memcmp(&cells[_test_off(page)[i]], row, sizeof(row)));
     }
}

/* Test: an in-process store keeps its pages in anonymous memory and never
 * holds a file descriptor. A compressed page is unmapped, and comes back
 * byte for byte when asked for. */
int
tytest_backlog_store_anon(void)
{
   const TermSrvBacklogPage *page;
   BacklogStore *bs;
   Termcell row[TEST_ANON_ROW_W];
   uint32_t i;
   const void *raw;
#if defined(__linux__)
   unsigned int fds;
   size_t raw_size;
#endif

   ecore_init();
#if defined(__linux__)
   fds = _test_fd_count();
#endif
   bs = _test_store_new(BACKLOG_STORE_ANON, 2048);
   assert(bs);
   for (i = 0; i < 1000; i++)
     {
        _test_row_fill(row, TEST_ANON_ROW_W, i * TEST_ANON_ROW_W);
        assert(backlog_store_append(bs, row, TEST_ANON_ROW_W, EINA_FALSE, EINA_TRUE, NULL));
     }
   assert(backlog_store_count(bs) == 4);
   for (i = 0; i < backlog_store_count(bs); i++)
     assert(backlog_store_page_fd(bs, i) == -1);
#if defined(__linux__)
   assert(_test_fd_count() == fds);
#endif
   page = backlog_store_page_get(bs, 0);
   assert(page);
   assert(page->magic == TERMSRV_BACKLOG_MAGIC && page->page_id == 0);
   _test_anon_page_check(page, 0);
   raw = page;
   assert(!backlog_store_page_get(bs, 4));
#if defined(__linux__)
   raw_size = _page_find(bs, 0)->map_size;
   assert(_test_range_mapped(raw, raw_size));
#endif

   /* the oldest pages go first: page 0 is in the first round */
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   assert(eina_list_count(bs->jobs) > 0);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
#if defined(__linux__)
   assert(!_test_range_mapped(raw, raw_size));
#else
   (void)raw;
#endif
   for (;;)
     {
        backlog_store_maintain(bs, ecore_time_get() + 6.0);
        if (eina_list_count(bs->jobs) == 0)
          break;
        _test_jobs_wait(bs);
     }
#if defined(__linux__)
   assert(_test_fd_count() == fds);
#endif
   page = backlog_store_page_get(bs, 0);
   assert(page);
   assert(page->magic == TERMSRV_BACKLOG_MAGIC && page->page_id == 0);
   _test_anon_page_check(page, 0);
   assert(backlog_store_page_get(bs, 0) == page);
   backlog_store_free(bs);
   ecore_shutdown();
   return 0;
}
/* Read a page of _test_pages_fill() rows through a mapping that the store
 * handed out. */
static void
_test_page_mapping_check(const TermSrvBacklogPage *page, uint32_t page_id)
{
   const TermSrvCell *cells = _test_page_cells(page);
   Termcell row[TEST_ROW_W];
   uint32_t i, n = atomic_load(&page->num_entries);

   assert(page->magic == TERMSRV_BACKLOG_MAGIC && page->page_id == page_id);
   assert(n == _TEST_ENTRIES);
   for (i = 0; i < n; i++)
     {
        _test_row_fill(row, TEST_ROW_W,
                       'a' + (page_id * _TEST_ENTRIES + i) % 26);
        assert(atomic_load(&_test_w(page)[i]) == TEST_ROW_W);
        assert(!memcmp(&cells[_test_off(page)[i]], row, sizeof(row)));
     }
}

static void
_test_held_evict(BacklogStoreBacking backing)
{
   const TermSrvBacklogPage *raw, *rebuilt;
   size_t rebuilt_size, raw_size;
   BacklogStore *bs;

   ecore_init();
   /* a raw page, held, outlives its eviction until released */
   bs = _test_store_new(backing, 300);
   assert(bs);
   _test_pages_fill(bs, 0, 300);
   backlog_store_hold(bs, 0);
   raw = backlog_store_page_get(bs, 0);
   assert(raw);
   raw_size = _page_find(bs, 0)->map_size;
   _test_pages_fill(bs, 300, 300);
   assert(backlog_store_first_id(bs) > 0);
   assert(!backlog_store_page_exists(bs, 0));
   assert(!backlog_store_page_get(bs, 0));
   assert(backlog_store_page_fd(bs, 0) == -1);
   backlog_store_hold(bs, 0);
   _test_page_mapping_check(raw, 0);
#if defined(__linux__)
   assert(_test_range_mapped(raw, raw_size));
#endif
   backlog_store_release(bs, 0);
   /* an ANON store keeps the mapping for its next page */
   if (backing == BACKLOG_STORE_ANON)
     assert(bs->spare == (TermSrvBacklogPage *)raw);
#if defined(__linux__)
   else
     assert(!_test_range_mapped(raw, raw_size));
#endif
   assert(!bs->detached);
   backlog_store_release(bs, 0);
   backlog_store_free(bs);

   /* so does a compressed page, through its rebuilt mapping, held twice */
   bs = _test_store_new(backing, 300);
   assert(bs);
   _test_pages_fill(bs, 0, 300);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   backlog_store_hold(bs, 0);
   backlog_store_hold(bs, 0);
   rebuilt = backlog_store_page_get(bs, 0);
   assert(rebuilt);
   rebuilt_size = _page_find(bs, 0)->export_size;
   _test_pages_fill(bs, 300, 300);
   assert(!backlog_store_page_exists(bs, 0));
   _test_page_mapping_check(rebuilt, 0);
   backlog_store_release(bs, 0);
   _test_page_mapping_check(rebuilt, 0);
#if defined(__linux__)
   assert(_test_range_mapped(rebuilt, rebuilt_size));
#endif
   backlog_store_release(bs, 0);
#if defined(__linux__)
   assert(!_test_range_mapped(rebuilt, rebuilt_size));
#else
   (void)rebuilt_size;
#endif
   assert(!bs->detached);
   backlog_store_free(bs);

   /* freeing the store ends the holds */
   bs = _test_store_new(backing, 300);
   assert(bs);
   _test_pages_fill(bs, 0, 300);
   backlog_store_hold(bs, 0);
   raw = backlog_store_page_get(bs, 0);
   raw_size = _page_find(bs, 0)->map_size;
   _test_pages_fill(bs, 300, 300);
   assert(eina_list_count(bs->detached) == 1);
   backlog_store_free(bs);
#if defined(__linux__)
   assert(!_test_range_mapped(raw, raw_size));
#endif
   ecore_shutdown();
}

/* Test: an evicted page that is held keeps its mapping, raw or rebuilt,
 * until its last release, which recycles a raw one of an ANON store, or
 * until the store is freed. */
int
tytest_backlog_store_held_evict(void)
{
   _test_backings_run(_test_held_evict);
   return 0;
}

/* The widths in the header of the head do not steer pop, nor do the page
 * ids in the header of a page being compressed, or of a held page once
 * evicted: the store never reads back what it stores there. */
static void
_test_pop_untrusted(void)
{
   BacklogStore *bs = backlog_store_new("test", BACKLOG_STORE_MEMFD,
                                        _TEST_SCROLLBACK);
   TermSrvBacklogPage *rw;

   assert(bs);
   _test_pages_fill(bs, 0, 3);
   rw = _page_find(bs, 0)->header;
   atomic_store(&rw->num_entries, 77);
   atomic_store(&_test_w(rw)[1], 0xffffffff);
   atomic_store(&_test_w(rw)[2], 1);
   assert(backlog_store_pop(bs));
   assert(atomic_load(&rw->num_entries) == 2);
   assert(backlog_store_pop(bs));
   assert(atomic_load(&rw->num_entries) == 1);
   _test_pages_fill(bs, 1, 1);
   assert(atomic_load(&rw->num_entries) == 2);
   assert(_test_off(rw)[1] == TEST_ROW_W);
   assert(atomic_load(&_test_w(rw)[1]) == TEST_ROW_W);
   backlog_store_free(bs);

   bs = _test_store_new(BACKLOG_STORE_MEMFD, 300);
   assert(bs);
   _test_pages_fill(bs, 0, 2 * _TEST_ENTRIES + 1);
   backlog_store_hold(bs, 0);
   rw = _page_find(bs, 1)->header;
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   assert(_page_find(bs, 1)->state == PAGE_COMPRESSING);
   rw->page_id = 999;
   assert(backlog_store_pop(bs));
   assert(backlog_store_pop(bs));
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   assert(atomic_load(&rw->num_entries) == _TEST_ENTRIES - 1);
   _test_pages_fill(bs, 2 * _TEST_ENTRIES - 1, 1);
   assert(atomic_load(&rw->num_entries) == _TEST_ENTRIES);
   assert(_test_off(rw)[_TEST_ENTRIES - 1] ==
          (_TEST_ENTRIES - 1) * TEST_ROW_W);

   _test_pages_fill(bs, 2 * _TEST_ENTRIES, 300);
   assert(backlog_store_first_id(bs) > 0);
   assert(eina_list_count(bs->detached) == 1);
   ((BacklogStorePage *)eina_list_data_get(bs->detached))->header->page_id =
      7;
   backlog_store_release(bs, 0);
   assert(!bs->detached);
   backlog_store_free(bs);
}

/* Test: backlog_store_pop() takes back the newest entry of the head, and
 * the next append starts where it started or extends the entry before. */
static void
_test_pop_head(BacklogStoreBacking backing)
{
   const TermSrvBacklogPage *page;
   BacklogStore *bs;
   Termcell row[TEST_ROW_W];
   uint32_t off;

   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   assert(!backlog_store_pop(bs));
   _test_pages_fill(bs, 0, 1);
   assert(backlog_store_pop(bs));
   assert(!backlog_store_pop(bs));
   assert(backlog_store_count(bs) == 1);
   backlog_store_free(bs);

   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   _test_pages_fill(bs, 0, 3);
   page = _test_page_map(bs, 0);
   off = _test_off(page)[2];
   assert(atomic_load(&page->generation) == 0);
   assert(backlog_store_pop(bs));
   assert(atomic_load(&page->generation) == 1);
   assert(atomic_load(&page->num_entries) == 2);
   assert(atomic_load(&_test_w(page)[2]) == 0);
   _test_pages_fill(bs, 5, 1);
   assert(atomic_load(&page->num_entries) == 3);
   assert(_test_off(page)[2] == off);
   assert(atomic_load(&_test_w(page)[2]) == TEST_ROW_W);
   assert(_test_page_cells(page)[off].codepoint == 'a' + 5);

   assert(backlog_store_pop(bs));
   _test_row_fill(row, 5, 'A');
   assert(backlog_store_append(bs, row, 5, EINA_TRUE, EINA_TRUE, NULL));
   assert(atomic_load(&page->num_entries) == 2);
   assert(atomic_load(&_test_w(page)[1]) == TEST_ROW_W + 5);
   assert(_test_page_cells(page)[_test_off(page)[1] + TEST_ROW_W]
          .codepoint == 'A');
   _test_page_unmap(bs, page);
   backlog_store_free(bs);

   if (backing == BACKLOG_STORE_MEMFD)
     _test_pop_untrusted();
}

/* Test: an empty head is dropped and the previous page, RAW or COMPRESSED,
 * is the head again, with its cells as they were. The dropped head, held
 * or not, comes back as the next head with its id and memory, and is
 * hidden from the store meanwhile: a late release reaches it, and eviction
 * and free deal with it. */
static void
_test_pop_reopen(BacklogStoreBacking backing)
{
   const TermSrvBacklogPage *rebuilt, *page;
   static uint32_t buf[TERMSRV_MAX_MSG_PAYLOAD / sizeof(uint32_t)];
   TermSrvBacklogPage *parked;
   BacklogStore *bs;
   uint32_t i;
   TermSrvMsgBacklogMapReq *echo = (TermSrvMsgBacklogMapReq *)buf;
   int parked_fd, rebuilt_fd;

   /* a RAW previous page, and a held head dropped then released late */
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   _test_pages_fill(bs, 0, _TEST_ENTRIES + 1);
   assert(backlog_store_count(bs) == 2);
   backlog_store_hold(bs, 1);
   parked = _page_find(bs, 1)->header;
   parked_fd = backlog_store_page_fd(bs, 1);
   assert(backlog_store_pop(bs));
   assert(backlog_store_count(bs) == 2);
   assert(backlog_store_pop(bs));
   assert(backlog_store_count(bs) == 1);
   assert(backlog_store_first_id(bs) == 0);
   assert(!backlog_store_page_exists(bs, 1));
   assert(!backlog_store_page_get(bs, 1));
   assert(backlog_store_page_fd(bs, 1) < 0);
   assert(backlog_store_map_write(bs, 0, 10, buf, sizeof(buf)) >
          sizeof(*echo));
   assert(echo->first_page_id == 0 && echo->count == 1);
   backlog_store_maintain(bs, ecore_loop_time_get());
   backlog_store_maintain(bs, ecore_loop_time_get() + BACKLOG_QUIET_SECONDS -
                          1.0);
   assert(eina_list_count(bs->jobs) == 0);
   page = _test_page_map(bs, 0);
   assert(atomic_load(&page->num_entries) == _TEST_ENTRIES - 1);
   _test_page_unmap(bs, page);
   _test_page_check(bs, 0);
   backlog_store_release(bs, 1);
   assert(bs->pages[1].refs == 0);
   _test_pages_fill(bs, _TEST_ENTRIES - 1, 1);
   assert(backlog_store_count(bs) == 1);
   _test_page_check(bs, 0);
   _test_pages_fill(bs, _TEST_ENTRIES, 1);
   assert(backlog_store_count(bs) == 2);
   assert(_page_find(bs, 1)->header == parked);
   assert(backlog_store_page_fd(bs, 1) == parked_fd);
   assert(_page_find(bs, 1)->refs == 0);
   _test_page_check(bs, 1);

   /* held across the drop and back: the release ends that hold */
   backlog_store_hold(bs, 1);
   assert(backlog_store_pop(bs));
   assert(backlog_store_pop(bs));
   _test_pages_fill(bs, _TEST_ENTRIES - 1, 2);
   assert(_page_find(bs, 1)->refs == 1);
   backlog_store_release(bs, 1);
   assert(_page_find(bs, 1)->refs == 0);
   /* freed with a parked page */
   assert(backlog_store_pop(bs));
   assert(backlog_store_pop(bs));
   backlog_store_free(bs);

   /* COMPRESSED previous pages, rebuilt already or not */
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   _test_pages_fill(bs, 0, 2 * _TEST_ENTRIES + 1);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   assert(_page_find(bs, 1)->state == PAGE_COMPRESSED);
   rebuilt = backlog_store_page_get(bs, 1);
   assert(rebuilt);
   rebuilt_fd = backlog_store_page_fd(bs, 1);
   assert(backlog_store_pop(bs));
   assert(backlog_store_pop(bs));
   assert(backlog_store_count(bs) == 2);
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   assert(!_page_find(bs, 1)->blob);
   assert(!_page_find(bs, 1)->export_map);
   assert(_page_find(bs, 1)->header == rebuilt);
   assert(backlog_store_page_get(bs, 1) == rebuilt);
   assert(backlog_store_page_fd(bs, 1) == rebuilt_fd);
   _test_page_check(bs, 1);
   _test_pages_fill(bs, 2 * _TEST_ENTRIES - 1, 1);
   _test_page_check(bs, 1);
   for (i = 0; i < _TEST_ENTRIES + 1; i++)
     assert(backlog_store_pop(bs));
   assert(backlog_store_count(bs) == 1);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   _test_page_check(bs, 0);
   _test_pages_fill(bs, _TEST_ENTRIES - 1, _TEST_ENTRIES + 2);
   assert(backlog_store_count(bs) == 3);
   for (i = 0; i < 3; i++)
     _test_page_check(bs, i);
   backlog_store_free(bs);

   /* eviction, at the end of a job, moves the parked page along */
   bs = _test_store_new(backing, 200);
   assert(bs);
   _test_pages_fill(bs, 0, _TEST_ENTRIES + 1);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSING);
   _test_pages_fill(bs, _TEST_ENTRIES + 1, _TEST_ENTRIES);
   assert(backlog_store_count(bs) == 3);
   parked = _page_find(bs, 2)->header;
   assert(backlog_store_pop(bs));
   assert(backlog_store_pop(bs));
   assert(backlog_store_count(bs) == 2);
   _test_jobs_wait(bs);
   assert(backlog_store_first_id(bs) == 1);
   assert(backlog_store_count(bs) == 1);
   _test_pages_fill(bs, 2 * _TEST_ENTRIES - 1, 2);
   assert(backlog_store_count(bs) == 2);
   assert(_page_find(bs, 2)->header == parked);
   _test_page_check(bs, 1);
   _test_page_check(bs, 2);
   backlog_store_free(bs);
}

typedef struct
{
   Eina_Semaphore release;
   _Atomic int    started;
   int            alive;
} Test_Blockers;

static void
_test_blocker_worker(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   Test_Blockers *blockers = data;

   atomic_fetch_add(&blockers->started, 1);
   eina_semaphore_lock(&blockers->release);
}

static void
_test_blocker_end(void *data, Ecore_Thread *thread EINA_UNUSED)
{
   Test_Blockers *blockers = data;

   blockers->alive--;
}

static Eina_Bool
_test_blockers_poll_cb(void *data)
{
   Test_Blockers *blockers = data;

   if (blockers->alive == 0)
     ecore_main_loop_quit();
   return ECORE_CALLBACK_RENEW;
}

/* Occupy every thread the pool may run, so that the jobs started next stay
 * queued. */
static void
_test_blockers_start(Test_Blockers *blockers)
{
   int i, max = ecore_thread_max_get();
   double until = ecore_time_get() + 10.0;

   assert(max > 0);
   memset(blockers, 0, sizeof(*blockers));
   assert(eina_semaphore_new(&blockers->release, 0));
   for (i = 0; i < max; i++)
     {
        assert(ecore_thread_run(_test_blocker_worker, _test_blocker_end,
                                _test_blocker_end, blockers));
        blockers->alive++;
     }
   while (atomic_load(&blockers->started) < max)
     {
        assert(ecore_time_get() < until);
        usleep(1000);
     }
   assert(ecore_thread_available_get() == 0);
}

static void
_test_blockers_end(Test_Blockers *blockers)
{
   Ecore_Timer *poll;
   int i;

   /* the count of eina_semaphore_release() is ignored with POSIX */
   for (i = 0; i < blockers->alive; i++)
     eina_semaphore_release(&blockers->release, 1);
   poll = ecore_timer_add(0.005, _test_blockers_poll_cb, blockers);
   ecore_main_loop_begin();
   ecore_timer_del(poll);
   eina_semaphore_free(&blockers->release);
}

static BacklogStoreJob *
_test_job_find(BacklogStore *bs, uint32_t page_id)
{
   BacklogStoreJob *job;
   Eina_List *l;

   EINA_LIST_FOREACH(bs->jobs, l, job)
     {
        if (job->page_id == page_id)
          return job;
     }
   return NULL;
}

/* Test: popping into a page being compressed takes the page back from its
 * job, whether the job has not started, without waiting for it, has ended
 * on its thread, or is running, and what is left of the job later leaves
 * the page alone. */
static void
_test_pop_compressing(BacklogStoreBacking backing)
{
   Test_Blockers blockers;
   BacklogStoreJob *job;
   BacklogStore *bs;
   const TermSrvBacklogPage *raw;
   Termcell *big;
   unsigned int jobs_alive;
   uint32_t i;

   /* not started: the worker will skip it */
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   _test_pages_fill(bs, 0, 2 * _TEST_ENTRIES + 1);
   raw = _page_find(bs, 1)->header;
   _test_blockers_start(&blockers);
   jobs_alive = _jobs_alive;
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   assert(eina_list_count(bs->jobs) == 2);
   assert(_page_find(bs, 1)->state == PAGE_COMPRESSING);
   job = _test_job_find(bs, 1);
   assert(job);
   assert(backlog_store_pop(bs));
   assert(backlog_store_pop(bs));
   assert(job->claim == JOB_ABANDONED && !job->bs);
   assert(_jobs_alive == jobs_alive + 2);
   assert(eina_list_count(bs->jobs) == 1);
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   assert(_page_find(bs, 1)->header == raw);
   _test_blockers_end(&blockers);
   _test_jobs_wait(NULL);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   _test_page_check(bs, 1);
   backlog_store_free(bs);

   /* ended on its thread, its end not run yet: detached */
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   _test_pages_fill(bs, 0, 2 * _TEST_ENTRIES + 1);
   raw = _page_find(bs, 1)->header;
   jobs_alive = _jobs_alive;
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   job = _test_job_find(bs, 1);
   assert(job);
   eina_semaphore_lock(&job->done);
   eina_semaphore_release(&job->done, 1);
   assert(backlog_store_pop(bs));
   assert(backlog_store_pop(bs));
   assert(job->claim == JOB_RUNNING && !job->bs);
   assert(_jobs_alive == jobs_alive + 2);
   assert(eina_list_count(bs->jobs) == 1);
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   _test_jobs_wait(NULL);
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   assert(_page_find(bs, 1)->header == raw);
   assert(_page_find(bs, 1)->attempts == 0);
   assert(!_page_find(bs, 1)->blob);
   _test_page_check(bs, 1);
   _test_pages_fill(bs, 2 * _TEST_ENTRIES - 1, 2);
   _test_page_check(bs, 1);
   _test_page_check(bs, 2);
   backlog_store_free(bs);

   /* running, on pages that take a while to compress: pop waits for it */
   big = calloc(TERMSRV_BACKLOG_PAGE_SEAL_CELLS, sizeof(Termcell));
   assert(big);
   for (i = 0; i < TERMSRV_BACKLOG_PAGE_SEAL_CELLS; i++)
     big[i].codepoint = 'a' + i % 26;
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   for (i = 0; i < 3; i++)
     assert(backlog_store_append(bs, big, TERMSRV_BACKLOG_PAGE_SEAL_CELLS,
                                 EINA_FALSE, EINA_TRUE, NULL));
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   assert(eina_list_count(bs->jobs) == 2);
   job = _test_job_find(bs, 1);
   assert(job);
   while (atomic_load(&job->claim) == JOB_QUEUED)
     usleep(100);
   assert(backlog_store_pop(bs));
   assert(backlog_store_pop(bs));
   assert(job->claim == JOB_RUNNING && !job->bs);
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   assert(backlog_store_append(bs, big, 10, EINA_FALSE, EINA_TRUE, NULL));
   _test_jobs_wait(NULL);
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   raw = _test_page_map(bs, 1);
   assert(atomic_load(&raw->num_entries) == 1);
   assert(_test_off(raw)[0] == 0);
   assert(atomic_load(&_test_w(raw)[0]) == 10);
   assert(_test_page_cells(raw)[9].codepoint == 'j');
   _test_page_unmap(bs, raw);
   backlog_store_free(bs);
   free(big);
}

#if defined(__linux__)
static uint32_t _test_moved_id, _test_moved_calls;

static void
_test_moved_cb(void *data EINA_UNUSED, uint32_t page_id)
{
   _test_moved_id = page_id;
   _test_moved_calls++;
}

/* Maps a page right after the mapping of page, unless something is there
 * already: either way the page cannot grow in place. Returns the mapping to
 * unmap, or NULL. */
static void *
_test_after_block(const BacklogStorePage *page)
{
   void *want = (unsigned char *)page->header + page->map_size, *got;

   got = mmap(want, 4096, PROT_NONE,
              MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
   if (got == MAP_FAILED)
     {
        assert(errno == EEXIST);
        return NULL;
     }
   assert(got == want);
   return got;
}

#define TEST_GROW_CHUNK 65536u
#define TEST_GROW_CELLS (32u * TEST_GROW_CHUNK)

/* Test: a page maps what its entries are expected to take, and the head
 * doubles it as an entry outgrows it, up to the whole page, and whoever set
 * the moved callback is told of each growth. With something mapped right
 * after it, it moves: where it was is unmapped, and the cells are all there,
 * through the store and, for a MEMFD store, through the memfd that clients
 * map. A page keeps what it mapped once sealed, and so does the spare. */
static void
_test_grow(BacklogStoreBacking backing)
{
   const TermSrvBacklogPage *client;
   const Termcell *cells;
   BacklogStorePage *page;
   const void *old;
   BacklogStore *bs;
   Termcell *chunk;
   void *block;
   size_t reserve, map_size;
   uint32_t i, w, page_id, grows = 0;
   struct stat st;

   chunk = calloc(TEST_GROW_CHUNK, sizeof(Termcell));
   assert(chunk);
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   backlog_store_moved_cb_set(bs, _test_moved_cb, NULL);
   _test_moved_calls = 0;
   reserve = _page_used_size(bs, _TEST_ENTRIES * PAGE_RESERVE_ENTRY_CELLS *
                             sizeof(Termcell));
   assert(bs->reserve_size == reserve && reserve < bs->geo.page_size);
   _test_pages_fill(bs, 0, 3);
   page = _page_find(bs, 0);
   assert(page->map_size == reserve);
   if (backing == BACKLOG_STORE_MEMFD)
     assert(fstat(page->fd, &st) == 0 &&
            (size_t)st.st_size == bs->geo.page_size);

   old = page->header;
   block = _test_after_block(page);
   for (i = 0; i < TEST_GROW_CELLS; i += TEST_GROW_CHUNK)
     {
        uint32_t k;

        for (k = 0; k < TEST_GROW_CHUNK; k++)
          chunk[k].codepoint = 'a' + (i + k) % 26;
        map_size = page->map_size;
        assert(backlog_store_append(bs, chunk, TEST_GROW_CHUNK, i > 0,
                                    EINA_TRUE, NULL));
        page = _page_find(bs, 0);
        if (page->map_size != map_size)
          {
             assert(page->map_size == MIN(2 * map_size, bs->geo.page_size) ||
                    page->map_size > 2 * map_size);
             grows++;
          }
        if (i == 0)
          {
             /* it had to move */
             assert(_test_moved_calls == 1 && _test_moved_id == 0);
             assert(page->header != old);
             assert(!_test_range_mapped(old, 1));
          }
     }
   assert(grows >= 4);
   assert(_test_moved_calls == grows);
   assert(page->map_size >= bs->geo.header_size + (3 * TEST_ROW_W +
                                                   TEST_GROW_CELLS) *
          sizeof(Termcell));
   cells = backlog_store_newest_get(bs, &w, &page_id);
   assert(cells && page_id == 0 && w == TEST_GROW_CELLS);
   for (i = 0; i < w; i++)
     assert(cells[i].codepoint == 'a' + i % 26);
   client = _test_page_map(bs, 0);
   assert(atomic_load(&client->num_entries) == 4);
   assert(atomic_load(&_test_w(client)[3]) == TEST_GROW_CELLS);
   assert(_test_page_cells(client)[_test_off(client)[3] + TEST_GROW_CELLS - 1]
          .codepoint == 'a' + (TEST_GROW_CELLS - 1) % 26);
   for (i = 0; i < 3; i++)
     assert(_test_page_cells(client)[_test_off(client)[i]].codepoint ==
            'a' + i);
   _test_page_unmap(bs, client);

   /* sealed, it keeps what it maps */
   map_size = page->map_size;
   _test_pages_fill(bs, 3, 1);
   assert(backlog_store_count(bs) == 2);
   assert(_page_find(bs, 0)->map_size == map_size);
   assert(_page_find(bs, 1)->map_size == reserve);
   if (block)
     munmap(block, 4096);
   backlog_store_free(bs);

   /* the spare keeps its size, and the page made of it too */
   if (backing == BACKLOG_STORE_ANON)
     {
        bs = backlog_store_new("test", backing, 100);
        assert(bs && bs->geo.entries_per_page == 64);
        assert(backlog_store_append(bs, chunk, TEST_GROW_CHUNK, EINA_FALSE,
                                    EINA_TRUE, NULL));
        map_size = _page_find(bs, 0)->map_size;
        assert(map_size > bs->reserve_size);
        _test_pages_fill(bs, 0, 3 * 64 - 1);
        assert(backlog_store_first_id(bs) == 1);
        assert(bs->spare && bs->spare_size == map_size);
        _test_pages_fill(bs, 0, 1);
        assert(!bs->spare);
        assert(_page_find(bs, 3)->map_size == map_size);
        backlog_store_free(bs);
     }
   free(chunk);
}
#endif

int
tytest_backlog_store_grow(void)
{
#if defined(__linux__)
   ecore_init();
   _test_backings_run(_test_grow);
   ecore_shutdown();
#endif
   return 0;
}

/* What a page needs mapped at the top of what its cells can take: the
 * most a page holds is a sealed page's worth of cells plus the entry in
 * progress at its maximal width, and that sum is not a multiple of the
 * system page, so rounding the mapping up alone would reach past the
 * end of the memfd a MEMFD store sizes to geo.page_size. */
static void
_test_used_size(BacklogStoreBacking backing)
{
   BacklogStore *bs;
   size_t capacity, cells_size;

   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   capacity = (size_t)(TERMSRV_BACKLOG_PAGE_SEAL_CELLS +
                       TERMSRV_BACKLOG_ENTRY_MAX_CELLS) * sizeof(TermSrvCell);
   assert(bs->geo.page_size == bs->geo.header_size + capacity);

   /* whatever the cells take, the mapping never exceeds a whole page */
   for (cells_size = capacity;
        cells_size > capacity - bs->sys_page_size;
        cells_size -= sizeof(TermSrvCell))
     assert(_page_used_size(bs, cells_size) <= bs->geo.page_size);
   if (capacity % bs->sys_page_size)
     /* at the top the round-up alone would overshoot the page */
     assert(_page_used_size(bs, capacity) == bs->geo.page_size);
   backlog_store_free(bs);
}

int
tytest_backlog_store_used_size(void)
{
   _test_backings_run(_test_used_size);
   return 0;
}

static void
_test_pop(BacklogStoreBacking backing)
{
   ecore_init();
   _test_pop_head(backing);
   _test_pop_reopen(backing);
   _test_pop_compressing(backing);
   ecore_shutdown();
}

int
tytest_backlog_store_pop(void)
{
   _test_backings_run(_test_pop);
   return 0;
}

/* Test: a store that replaces another one goes on from its ids, a parked
 * head's included, and the late releases of the old pages leave the holds
 * on its own alone. */
static void
_test_next_id(BacklogStoreBacking backing)
{
   BacklogStore *old, *bs;
   uint32_t next_id;

   ecore_init();
   old = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(old);
   assert(backlog_store_next_id(old) == 0);
   _test_pages_fill(old, 0, _TEST_ENTRIES + 1);
   backlog_store_hold(old, 0);
   backlog_store_hold(old, 1);
   assert(backlog_store_pop(old) && backlog_store_pop(old));
   assert(backlog_store_count(old) == 1 && old->parked == 1);
   next_id = backlog_store_next_id(old);
   assert(next_id == 2);
   backlog_store_free(old);

   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   backlog_store_first_id_set(bs, next_id);
   assert(backlog_store_first_id(bs) == next_id);
   assert(backlog_store_count(bs) == 0);
   _test_pages_fill(bs, 0, 1);
   assert(backlog_store_first_id(bs) == next_id);
   assert(backlog_store_count(bs) == 1);
   assert(backlog_store_next_id(bs) == next_id + 1);
   backlog_store_hold(bs, next_id);
   backlog_store_release(bs, 0);
   backlog_store_release(bs, 1);
   backlog_store_release(bs, 1);
   assert(_page_find(bs, next_id)->refs == 1);
   assert(!backlog_store_page_exists(bs, 0));
   assert(!backlog_store_page_exists(bs, 1));
   backlog_store_release(bs, next_id);
   assert(_page_find(bs, next_id)->refs == 0);
   backlog_store_free(bs);
   ecore_shutdown();
}

int
tytest_backlog_store_next_id(void)
{
   _test_backings_run(_test_next_id);
   return 0;
}

typedef struct
{
   uint32_t total[16];
   uint32_t calls;
   uint32_t largest;
} Test_Links;

static void
_test_links_cb(void *data, uint16_t link_id, uint16_t count)
{
   Test_Links *links = data;

   assert(link_id > 0 && link_id < 16 && count > 0);
   links->total[link_id] += count;
   links->calls++;
   links->largest = MAX(links->largest, count);
}

static BacklogStore *
_test_links_store_new(BacklogStoreBacking backing, uint32_t max_entries,
                      Test_Links *links)
{
   BacklogStore *bs = _test_store_new(backing, max_entries);

   backlog_store_link_release_cb_set(bs, _test_links_cb, links);
   return bs;
}

/* Append a row of the given link ids. */
static void
_test_links_append(BacklogStore *bs, const uint16_t *ids, int n,
                   Eina_Bool extends)
{
   Termcell row[8];
   int i;

   assert(n <= 8);
   memset(row, 0, sizeof(row));
   for (i = 0; i < n; i++)
     {
        row[i].codepoint = 'a' + i;
        row[i].att.link_id = ids[i];
     }
   assert(backlog_store_append(bs, row, n, extends, EINA_TRUE, NULL));
}

/* Wide enough for the pages to be worth compressing */
static void
_test_links_plain(BacklogStore *bs, uint32_t count)
{
   Termcell row[16];
   uint32_t i;

   memset(row, 0, sizeof(row));
   for (i = 0; i < count; i++)
     assert(backlog_store_append(bs, row, 16, EINA_FALSE, EINA_FALSE, NULL));
}

/* Test: every page releases the link ids of its cells once, when it is
 * evicted, popped from, or freed with the store. */
static void
_test_links_basic(BacklogStoreBacking backing)
{
   const uint16_t three_three_seven[] = { 3, 3, 7 }, three[] = { 3 },
      three_seven[] = { 3, 7 };
   Test_Links links = { { 0 }, 0, 0 };
   BacklogStore *bs = _test_links_store_new(backing, 2 * _TEST_ENTRIES,
                                            &links);

   _test_links_append(bs, three_three_seven, 3, EINA_FALSE);
   _test_links_plain(bs, _TEST_ENTRIES - 1);
   _test_links_append(bs, three, 1, EINA_FALSE);
   _test_links_plain(bs, 2 * _TEST_ENTRIES - 2);
   assert(backlog_store_first_id(bs) == 0);
   assert(links.calls == 0);
   _test_links_plain(bs, 1);
   assert(backlog_store_first_id(bs) == 1);
   assert(links.total[3] == 2 && links.total[7] == 1 && links.calls == 2);

   _test_links_append(bs, three_seven, 2, EINA_FALSE);
   assert(links.total[3] == 2 && links.total[7] == 1 && links.calls == 2);
   assert(backlog_store_pop(bs));
   assert(links.total[3] == 3 && links.total[7] == 2 && links.calls == 4);

   _test_links_append(bs, three, 1, EINA_FALSE);
   backlog_store_free(bs);
   assert(links.total[3] == 5 && links.total[7] == 2 && links.calls == 6);
}

/* Test: an evicted page that is still held gives its links back when it is
 * evicted, not when it is released. */
static void
_test_links_held(BacklogStoreBacking backing)
{
   const uint16_t three[] = { 3 };
   Test_Links links = { { 0 }, 0, 0 };
   BacklogStore *bs = _test_links_store_new(backing, _TEST_ENTRIES, &links);

   _test_links_append(bs, three, 1, EINA_FALSE);
   _test_links_plain(bs, _TEST_ENTRIES - 1);
   backlog_store_hold(bs, 0);
   _test_links_plain(bs, _TEST_ENTRIES);
   assert(backlog_store_first_id(bs) == 1);
   assert(links.total[3] == 1 && links.calls == 1);
   backlog_store_release(bs, 0);
   assert(links.total[3] == 1 && links.calls == 1);
   backlog_store_free(bs);
   assert(links.total[3] == 1 && links.calls == 1);

   /* held until the store is freed */
   memset(&links, 0, sizeof(links));
   bs = _test_links_store_new(backing, _TEST_ENTRIES, &links);
   _test_links_append(bs, three, 1, EINA_FALSE);
   _test_links_plain(bs, _TEST_ENTRIES - 1);
   backlog_store_hold(bs, 0);
   _test_links_plain(bs, _TEST_ENTRIES);
   backlog_store_free(bs);
   assert(links.total[3] == 1 && links.calls == 1);
}

/* Test: a head that pop dropped keeps nothing to release, and the page that
 * reuses it counts afresh. */
static void
_test_links_parked(BacklogStoreBacking backing)
{
   const uint16_t four_four[] = { 4, 4 }, four[] = { 4 };
   Test_Links links = { { 0 }, 0, 0 };
   BacklogStore *bs = _test_links_store_new(backing, 4 * _TEST_ENTRIES,
                                            &links);

   _test_links_plain(bs, _TEST_ENTRIES);
   _test_links_append(bs, four_four, 2, EINA_FALSE);
   assert(backlog_store_pop(bs));
   assert(links.total[4] == 2 && links.calls == 1);
   assert(backlog_store_pop(bs));
   assert(backlog_store_count(bs) == 1);
   _test_links_plain(bs, 1);
   _test_links_append(bs, four, 1, EINA_FALSE);
   assert(links.calls == 1);
   backlog_store_free(bs);
   assert(links.total[4] == 3 && links.calls == 2);
}

/* Test: an extended entry is released whole by pop, and a table never
 * releases more than it holds. */
static void
_test_links_extend(BacklogStoreBacking backing)
{
   const uint16_t eight[] = { 8 }, eight_eight[] = { 8, 8 };
   Test_Links links = { { 0 }, 0, 0 };
   BacklogStore *bs = _test_links_store_new(backing, 4 * _TEST_ENTRIES,
                                            &links);
   Termcell *cells;

   _test_links_append(bs, eight, 1, EINA_FALSE);
   _test_links_append(bs, eight_eight, 2, EINA_TRUE);
   assert(backlog_store_pop(bs));
   assert(links.total[8] == 3 && links.calls == 1);

   /* cells a client rewrote in the page: the table gives what it has */
   _test_links_append(bs, eight, 1, EINA_FALSE);
   cells = (Termcell *)_page_cells(bs->pages[0].header,
                                   bs->geo.header_size);
   cells[0].att.link_id = 9;
   cells[1].att.link_id = 8;
   assert(backlog_store_pop(bs));
   assert(links.total[9] == 0 && links.total[8] == 3);
   backlog_store_free(bs);
   assert(links.total[8] == 4 && links.total[9] == 0);
}

/* Test: the table of a compressed page needs no rebuilding to be released,
 * and a rebuilt page pops with it. */
static void
_test_links_compressed(BacklogStoreBacking backing)
{
   const uint16_t six[] = { 6, 6 };
   Test_Links links = { { 0 }, 0, 0 };
   BacklogStore *bs;

   ecore_init();
   bs = _test_links_store_new(backing, _TEST_ENTRIES, &links);
   _test_links_append(bs, six, 2, EINA_FALSE);
   _test_links_plain(bs, _TEST_ENTRIES);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   assert(links.calls == 0);
   _test_links_plain(bs, _TEST_ENTRIES - 1);
   assert(backlog_store_first_id(bs) == 1);
   assert(links.total[6] == 2 && links.calls == 1);
   backlog_store_free(bs);

   memset(&links, 0, sizeof(links));
   bs = _test_links_store_new(backing, 4 * _TEST_ENTRIES, &links);
   _test_links_plain(bs, _TEST_ENTRIES - 1);
   _test_links_append(bs, six, 2, EINA_FALSE);
   _test_links_plain(bs, 1);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   assert(backlog_store_pop(bs));
   assert(links.calls == 0);
   assert(backlog_store_pop(bs));
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(links.total[6] == 2 && links.calls == 1);
   backlog_store_free(bs);
   assert(links.total[6] == 2 && links.calls == 1);
   ecore_shutdown();
}

/* Test: more references to a link than a uint16_t counts are released in
 * several calls. */
static void
_test_links_many(BacklogStoreBacking backing)
{
   const size_t n = 3 * 65535u + 5;
   Test_Links links = { { 0 }, 0, 0 };
   BacklogStore *bs = _test_links_store_new(backing, 4 * _TEST_ENTRIES,
                                            &links);
   Termcell *cells = calloc(n, sizeof(Termcell));
   size_t i;

   assert(cells);
   for (i = 0; i < n; i++)
     cells[i].att.link_id = 5;
   assert(backlog_store_append(bs, cells, n, EINA_FALSE, EINA_TRUE, NULL));
   assert(backlog_store_pop(bs));
   assert(links.total[5] == n && links.calls == 4 && links.largest == 65535);
   assert(backlog_store_append(bs, cells, n, EINA_FALSE, EINA_TRUE, NULL));
   backlog_store_free(bs);
   assert(links.total[5] == 2 * n && links.calls == 8 &&
          links.largest == 65535);
   free(cells);
}

static void
_test_links(BacklogStoreBacking backing)
{
   _test_links_basic(backing);
   _test_links_held(backing);
   _test_links_parked(backing);
   _test_links_extend(backing);
   _test_links_compressed(backing);
   _test_links_many(backing);
}

int
tytest_backlog_store_links(void)
{
   _test_backings_run(_test_links);
   return 0;
}

/* The codepoint of the cell (x, y) of the block id, as termpty_block_id_get()
 * reads it. */
static Eina_Unicode
_test_block_codepoint(unsigned int id, unsigned int x, unsigned int y)
{
   return 0x80000000u | (id << 18) | (x << 9) | y;
}

static void
_test_blocks_cb(void *data, uint16_t block_id, uint16_t count)
{
   Test_Links *blocks = data;

   assert(block_id < 16 && count > 0);
   blocks->total[block_id] += count;
   blocks->calls++;
   blocks->largest = MAX(blocks->largest, count);
}

static BacklogStore *
_test_blocks_store_new(BacklogStoreBacking backing, uint32_t max_entries,
                       Test_Links *blocks, Test_Links *links)
{
   BacklogStore *bs = _test_store_new(backing, max_entries);

   backlog_store_block_release_cb_set(bs, _test_blocks_cb, blocks);
   backlog_store_link_release_cb_set(bs, _test_links_cb, links);
   return bs;
}

/* Append a row of cells that show the given block ids, a link on the ones
 * of link_id when it is not 0. */
static void
_test_blocks_append(BacklogStore *bs, const unsigned int *ids, int n,
                    uint16_t link_id, Eina_Bool extends)
{
   Termcell row[8];
   int i;

   assert(n <= 8);
   memset(row, 0, sizeof(row));
   for (i = 0; i < n; i++)
     {
        row[i].codepoint = _test_block_codepoint(ids[i], i, 0);
        row[i].att.link_id = link_id;
     }
   assert(backlog_store_append(bs, row, n, extends, EINA_TRUE, NULL));
}

/* Test: the blocks a page's cells show are released once, like links, when
 * the page is evicted, popped from, or freed with the store; block 0 is a
 * block, and a link on a block cell is counted on its own. */
static void
_test_blocks_basic(BacklogStoreBacking backing)
{
   const unsigned int zero_zero_seven[] = { 0, 0, 7 }, zero[] = { 0 },
      three[] = { 3 };
   Test_Links blocks = { { 0 }, 0, 0 }, links = { { 0 }, 0, 0 };
   BacklogStore *bs = _test_blocks_store_new(backing, 2 * _TEST_ENTRIES,
                                             &blocks, &links);

   _test_blocks_append(bs, zero_zero_seven, 3, 2, EINA_FALSE);
   _test_links_plain(bs, _TEST_ENTRIES - 1);
   _test_blocks_append(bs, zero, 1, 0, EINA_FALSE);
   _test_links_plain(bs, 2 * _TEST_ENTRIES - 2);
   assert(backlog_store_first_id(bs) == 0);
   assert(blocks.calls == 0 && links.calls == 0);
   _test_links_plain(bs, 1);
   assert(backlog_store_first_id(bs) == 1);
   assert(blocks.total[0] == 2 && blocks.total[7] == 1 && blocks.calls == 2);
   assert(links.total[2] == 3 && links.calls == 1);

   _test_blocks_append(bs, three, 1, 0, EINA_FALSE);
   assert(blocks.calls == 2);
   assert(backlog_store_pop(bs));
   assert(blocks.total[3] == 1 && blocks.calls == 3);

   _test_blocks_append(bs, zero, 1, 0, EINA_FALSE);
   backlog_store_free(bs);
   assert(blocks.total[0] == 4 && blocks.total[7] == 1 &&
          blocks.total[3] == 1 && blocks.calls == 5);
}

/* Test: pop gives back what the table holds, whatever a client wrote in the
 * cells, and an extended entry whole. */
static void
_test_blocks_pop(BacklogStoreBacking backing)
{
   const unsigned int eight[] = { 8 }, eight_eight[] = { 8, 8 };
   Test_Links blocks = { { 0 }, 0, 0 }, links = { { 0 }, 0, 0 };
   BacklogStore *bs = _test_blocks_store_new(backing, 4 * _TEST_ENTRIES,
                                             &blocks, &links);
   Termcell *cells;

   _test_blocks_append(bs, eight, 1, 0, EINA_FALSE);
   _test_blocks_append(bs, eight_eight, 2, 0, EINA_TRUE);
   assert(backlog_store_pop(bs));
   assert(blocks.total[8] == 3 && blocks.calls == 1);

   _test_blocks_append(bs, eight, 1, 0, EINA_FALSE);
   cells = (Termcell *)_page_cells(bs->pages[0].header,
                                   bs->geo.header_size);
   cells[0].codepoint = _test_block_codepoint(9, 0, 0);
   cells[1].codepoint = _test_block_codepoint(8, 0, 0);
   assert(backlog_store_pop(bs));
   assert(blocks.total[9] == 0 && blocks.total[8] == 3);
   backlog_store_free(bs);
   assert(blocks.total[8] == 4 && blocks.total[9] == 0);
}

/* Test: the table of a compressed page needs no rebuilding to be released. */
static void
_test_blocks_compressed(BacklogStoreBacking backing)
{
   const unsigned int six[] = { 6, 6 };
   Test_Links blocks = { { 0 }, 0, 0 }, links = { { 0 }, 0, 0 };
   BacklogStore *bs;

   ecore_init();
   bs = _test_blocks_store_new(backing, _TEST_ENTRIES, &blocks, &links);
   _test_blocks_append(bs, six, 2, 0, EINA_FALSE);
   _test_links_plain(bs, _TEST_ENTRIES);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   assert(blocks.calls == 0);
   _test_links_plain(bs, _TEST_ENTRIES - 1);
   assert(backlog_store_first_id(bs) == 1);
   assert(blocks.total[6] == 2 && blocks.calls == 1);
   backlog_store_free(bs);
   assert(blocks.total[6] == 2 && blocks.calls == 1);
   ecore_shutdown();
}

/* Test: more references to a block than a uint16_t counts are released in
 * several calls. */
static void
_test_blocks_many(BacklogStoreBacking backing)
{
   const size_t n = 3 * 65535u + 5;
   Test_Links blocks = { { 0 }, 0, 0 }, links = { { 0 }, 0, 0 };
   BacklogStore *bs = _test_blocks_store_new(backing, 4 * _TEST_ENTRIES,
                                             &blocks, &links);
   Termcell *cells = calloc(n, sizeof(Termcell));
   size_t i;

   assert(cells);
   for (i = 0; i < n; i++)
     cells[i].codepoint = _test_block_codepoint(5, i & 0x1ff, 0);
   assert(backlog_store_append(bs, cells, n, EINA_FALSE, EINA_TRUE, NULL));
   assert(backlog_store_pop(bs));
   assert(blocks.total[5] == n && blocks.calls == 4 &&
          blocks.largest == 65535);
   assert(backlog_store_append(bs, cells, n, EINA_FALSE, EINA_TRUE, NULL));
   backlog_store_free(bs);
   assert(blocks.total[5] == 2 * n && blocks.calls == 8);
   free(cells);
}

static void
_test_blocks(BacklogStoreBacking backing)
{
   _test_blocks_basic(backing);
   _test_blocks_pop(backing);
   _test_blocks_compressed(backing);
   _test_blocks_many(backing);
}

int
tytest_backlog_store_blocks(void)
{
   _test_backings_run(_test_blocks);
   return 0;
}

#if defined(__linux__)
/* Noise that compression cannot shrink, the same for the same seed */
static void
_test_noise_row(Termcell *row, uint32_t seed)
{
   unsigned char *bytes = (unsigned char *)row;
   size_t i;

   for (i = 0; i < TEST_ROW_W * sizeof(Termcell); i++)
     {
        seed = seed * 1664525u + 1013904223u;
        bytes[i] = seed >> 24;
     }
}

/* Noise on the even pages of a store, letters on the odd ones */
static void
_test_budget_row(Termcell *row, uint32_t store, uint32_t entry)
{
   if ((entry / _TEST_ENTRIES) % 2 == 0)
     _test_noise_row(row, (store << 20) | entry);
   else
     _test_row_fill(row, TEST_ROW_W, 'a' + entry % 26);
}

/* Seal pages pages, and leave a head of one entry. */
static void
_test_budget_fill(BacklogStore *bs, uint32_t store, uint32_t pages)
{
   Termcell row[TEST_ROW_W];
   uint32_t i;

   for (i = 0; i <= pages * _TEST_ENTRIES; i++)
     {
        _test_budget_row(row, store, i);
        assert(backlog_store_append(bs, row, TEST_ROW_W, EINA_FALSE,
                                    EINA_FALSE, NULL));
     }
   assert(backlog_store_count(bs) == pages + 1);
}

/* Compare page_id, as a client maps it, with what _test_budget_fill()
 * stored. */
static void
_test_budget_check(BacklogStore *bs, uint32_t store, uint32_t page_id)
{
   const TermSrvBacklogPage *page = _test_page_map(bs, page_id);
   const TermSrvCell *cells = _test_page_cells(page);
   uint32_t i, n = atomic_load(&page->num_entries);
   Termcell row[TEST_ROW_W];

   assert(n > 0);
   for (i = 0; i < n; i++)
     {
        _test_budget_row(row, store, page_id * _TEST_ENTRIES + i);
        assert(_test_off(page)[i] == i * TEST_ROW_W);
        assert(atomic_load(&_test_w(page)[i]) == TEST_ROW_W);
        assert(!memcmp(&cells[_test_off(page)[i]], row, sizeof(row)));
     }
   _test_page_unmap(bs, page);
}
#endif

/* Test: while the MEMFD stores of the process hold more memfds than their
 * budget, the pages nobody holds are compressed at once, the oldest first,
 * across stores, and those that do not shrink are copied as they are, so
 * that their memfd closes too. They come back byte for byte, and as a head
 * again. A held page keeps its memfd, the rebuilt pages nobody holds go
 * first, a new page starts the work, and an ANON store holds no memfd. */
int
tytest_backlog_store_fd_budget(void)
{
#if defined(__linux__)
   const TermSrvBacklogPage *page;
   BacklogStore *bs[2], *anon;
   BacklogStorePage *p;
   Termcell row[TEST_ROW_W];
   unsigned int fds;
   uint32_t i, j;

   ecore_init();
   assert(backlog_store_raw_fds_get() == 0);
   fds = _test_fd_count();
   for (i = 0; i < 2; i++)
     {
        bs[i] = backlog_store_new("test", BACKLOG_STORE_MEMFD,
                                  _TEST_SCROLLBACK);
        assert(bs[i]);
        _test_budget_fill(bs[i], i, 6);
     }
   assert(backlog_store_raw_fds_get() == 2 * 7);
   assert(_test_fd_count() == fds + 2 * 7);

   backlog_store_hold(bs[0], 1);
   backlog_store_fd_budget_set(4);
   backlog_store_maintain(bs[0], ecore_time_get() + 0.1);
   assert(eina_list_count(bs[0]->jobs) == COMPRESS_JOBS_MAX);
   assert(eina_list_count(bs[1]->jobs) == COMPRESS_JOBS_MAX);
   _test_jobs_wait(NULL);
   assert(backlog_store_raw_fds_get() <= 4 + 2);
   assert(_test_fd_count() == fds + backlog_store_raw_fds_get());
   p = _page_find(bs[0], 1);
   assert(p->state == PAGE_RAW && p->fd >= 0);
   for (i = 0; i < 2; i++)
     for (j = 0; j < 6; j += 2)
       {
          p = _page_find(bs[i], j);
          assert(p->state == PAGE_COMPRESSED && p->stored_raw);
          assert(p->fd < 0);
          assert(_page_memory(p, p->cells_size) ==
                 p->header_size + p->cells_size);
       }
   /* only the newest of a store can be left */
   for (i = 0; i < 2; i++)
     for (j = 1; j < 6; j += 2)
       {
          p = _page_find(bs[i], j);
          assert(!p->stored_raw);
          if ((j < 5) && ((i != 0) || (j != 1)))
            assert(p->state == PAGE_COMPRESSED);
       }

   /* rebuilt for clients, and dropped unless held */
   backlog_store_hold(bs[1], 0);
   for (i = 0; i < 2; i++)
     for (j = 0; j < 7; j++)
       _test_budget_check(bs[i], i, j);
   assert(backlog_store_raw_fds_get() > 4 + 2);
   backlog_store_maintain(bs[0], ecore_time_get());
   for (i = 0; i < 2; i++)
     for (j = 0; j < 6; j++)
       assert((_page_find(bs[i], j)->export_fd >= 0) == (i == 1 && j == 0));
   _test_jobs_wait(NULL);
   assert(backlog_store_raw_fds_get() <= 4 + 2);
   assert(_test_fd_count() == fds + backlog_store_raw_fds_get());
   backlog_store_release(bs[0], 1);
   backlog_store_release(bs[1], 0);
   for (i = 0; i < 2; i++)
     backlog_store_free(bs[i]);
   assert(backlog_store_raw_fds_get() == 0);

   /* a page stored raw becomes the head again */
   backlog_store_fd_budget_set(0);
   bs[0] = backlog_store_new("test", BACKLOG_STORE_MEMFD, _TEST_SCROLLBACK);
   assert(bs[0]);
   _test_budget_fill(bs[0], 0, 1);
   backlog_store_maintain(bs[0], ecore_time_get());
   _test_jobs_wait(NULL);
   assert(_page_find(bs[0], 0)->stored_raw);
   assert(backlog_store_pop(bs[0]));
   assert(backlog_store_pop(bs[0]));
   assert(backlog_store_count(bs[0]) == 1);
   p = _page_find(bs[0], 0);
   assert(p->state == PAGE_RAW && !p->stored_raw && !p->blob);
   assert(p->fd >= 0);
   _test_budget_row(row, 0, _TEST_ENTRIES - 1);
   assert(backlog_store_append(bs[0], row, TEST_ROW_W, EINA_FALSE,
                               EINA_FALSE, NULL));
   page = _test_page_map(bs[0], 0);
   assert(atomic_load(&page->num_entries) == _TEST_ENTRIES);
   _test_page_unmap(bs[0], page);
   _test_budget_check(bs[0], 0, 0);
   backlog_store_free(bs[0]);

   /* a page that a client takes while it is copied keeps its memfd, and
    * once released is only copied */
   bs[0] = backlog_store_new("test", BACKLOG_STORE_MEMFD, _TEST_SCROLLBACK);
   assert(bs[0]);
   _test_budget_fill(bs[0], 0, 1);
   assert(_page_find(bs[0], 0)->state == PAGE_COMPRESSING);
   backlog_store_hold(bs[0], 0);
   _test_jobs_wait(NULL);
   p = _page_find(bs[0], 0);
   assert(p->state == PAGE_RAW && p->fd >= 0);
   assert(p->compress_poor && !p->stored_raw);
   backlog_store_release(bs[0], 0);
   backlog_store_maintain(bs[0], ecore_time_get());
   assert(((BacklogStoreJob *)eina_list_data_get(bs[0]->jobs))->copy_only);
   _test_jobs_wait(NULL);
   assert(_page_find(bs[0], 0)->stored_raw);
   _test_budget_check(bs[0], 0, 0);
   backlog_store_free(bs[0]);

   /* a page whose copies keep failing is given up on */
   backlog_store_fd_budget_set(UINT32_MAX);
   bs[0] = backlog_store_new("test", BACKLOG_STORE_MEMFD, _TEST_SCROLLBACK);
   assert(bs[0]);
   _test_budget_fill(bs[0], 0, 1);
   backlog_store_maintain(bs[0], ecore_time_get() + 6.0);
   _test_jobs_wait(NULL);
   p = _page_find(bs[0], 0);
   assert(p->state == PAGE_RAW);
   assert(p->compress_poor && (p->attempts == 0));
   p->attempts = COMPRESS_ATTEMPTS_MAX;
   backlog_store_fd_budget_set(0);
   backlog_store_maintain(bs[0], ecore_time_get() + 600.0);
   assert(!bs[0]->jobs);
   assert(_page_find(bs[0], 0)->state == PAGE_RAW);
   backlog_store_free(bs[0]);

   /* a held page evicted meanwhile lets go of its memfd, keeps its
    * mapping, and is no longer the store's to free */
   backlog_store_fd_budget_set(UINT32_MAX);
   bs[0] = _test_store_new(BACKLOG_STORE_MEMFD, 300);
   _test_pages_fill(bs[0], 0, 300);
   backlog_store_hold(bs[0], 0);
   page = backlog_store_page_get(bs[0], 0);
   backlog_store_fd_budget_set(0);
   _test_pages_fill(bs[0], 300, 300);
   assert(eina_list_count(bs[0]->detached) == 1);
   _test_jobs_wait(NULL);
   assert(_test_fd_count() == fds + backlog_store_raw_fds_get());
   assert(backlog_store_raw_fds_get() <= backlog_store_count(bs[0]));
   _test_page_mapping_check(page, 0);
   backlog_store_release(bs[0], 0);
   assert(!bs[0]->detached);
   assert(_test_fd_count() == fds + backlog_store_raw_fds_get());
   backlog_store_free(bs[0]);
   assert(backlog_store_raw_fds_get() == 0);

   /* opening a page starts the work, without waiting for maintain */
   bs[0] = backlog_store_new("test", BACKLOG_STORE_MEMFD, _TEST_SCROLLBACK);
   assert(bs[0]);
   _test_budget_fill(bs[0], 0, 2);
   assert(eina_list_count(bs[0]->jobs) == 2);
   _test_jobs_wait(NULL);
   assert(_page_find(bs[0], 0)->stored_raw);
   assert(_page_find(bs[0], 1)->state == PAGE_COMPRESSED);
   assert(!_page_find(bs[0], 1)->stored_raw);
   assert(backlog_store_raw_fds_get() == 1);
   _test_budget_check(bs[0], 0, 0);
   _test_budget_check(bs[0], 0, 1);
   backlog_store_free(bs[0]);

   /* an ANON store is left to its idle grace */
   anon = backlog_store_new("test", BACKLOG_STORE_ANON, _TEST_SCROLLBACK);
   assert(anon);
   _test_budget_fill(anon, 0, 2);
   backlog_store_maintain(anon, ecore_time_get() + 0.1);
   assert(!anon->jobs);
   assert(backlog_store_raw_fds_get() == 0);
   backlog_store_free(anon);

   backlog_store_fd_budget_set(UINT32_MAX);
   assert(_test_fd_count() == fds);
   ecore_shutdown();
#endif
   return 0;
}

#if defined(__linux__)
typedef struct
{
   uint32_t calls;
   uint32_t page_id;
   int      fd; /* a duplicate of the one given, or -1 */
} Test_Fd_Async;

static void
_test_fd_async_done(void *data, uint32_t page_id, int fd)
{
   Test_Fd_Async *got = data;

   got->calls++;
   got->page_id = page_id;
   got->fd = (fd >= 0) ? dup(fd) : -1;
}

static Eina_Bool
_test_rebuilds_poll_cb(void *data EINA_UNUSED)
{
   if (_rebuilds_alive == 0)
     ecore_main_loop_quit();
   return ECORE_CALLBACK_RENEW;
}

/* Run the main loop until the rebuilds of every store, freed ones
 * included, have ended. */
static void
_test_rebuilds_wait(void)
{
   Test_Wait wait = { NULL, EINA_FALSE };
   Ecore_Timer *poll = ecore_timer_add(0.005, _test_rebuilds_poll_cb, NULL);
   Ecore_Timer *timeout = ecore_timer_add(20.0, _test_timeout_cb, &wait);

   ecore_main_loop_begin();
   assert(!wait.timed_out);
   ecore_timer_del(poll);
   ecore_timer_del(timeout);
}

static void
_test_fd_async_check(BacklogStore *bs, Test_Fd_Async *got, uint32_t page_id)
{
   const TermSrvBacklogPage *page;

   assert(got->calls == 1);
   assert(got->page_id == page_id);
   assert(got->fd >= 0);
   page = mmap(NULL, bs->geo.page_size, PROT_READ, MAP_SHARED, got->fd, 0);
   assert(page != MAP_FAILED);
   assert(page->page_id == page_id);
   _test_page_rows_check(page, page_id);
   munmap((void *)page, bs->geo.page_size);
   close(got->fd);
   got->fd = -1;
   got->calls = 0;
}

/* Pages 0 and 1 compressed, the head 2 raw with 88 entries */
static BacklogStore *
_test_fd_async_store_new(BacklogStoreBacking backing, uint32_t max_entries)
{
   BacklogStore *bs = _test_store_new(backing, max_entries);

   _test_pages_fill(bs, 0, 2 * _TEST_ENTRIES + 88);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   assert(_page_find(bs, 1)->state == PAGE_COMPRESSED);
   assert(!_page_find(bs, 0)->export_map && !_page_find(bs, 1)->export_map);
   return bs;
}
#endif

/* Test: backlog_store_page_fd_async() rebuilds a compressed page of a MEMFD
 * store on a thread, once for all who ask meanwhile, and gives a raw or
 * rebuilt page at once. A page reopened by pop meanwhile is given as it
 * now is, an evicted one as -1, and nothing is given once the store is
 * freed. */
int
tytest_backlog_store_page_fd_async(void)
{
#if defined(__linux__)
   Test_Fd_Async got = { 0, 0, -1 }, got2 = { 0, 0, -1 };
   BacklogStore *bs;
   unsigned int fds;
   uint32_t raw_fds, i;

   ecore_init();
   fds = _test_fd_count();
   bs = _test_fd_async_store_new(BACKLOG_STORE_MEMFD, _TEST_SCROLLBACK);
   raw_fds = backlog_store_raw_fds_get();
   assert(backlog_store_page_fd_async(bs, 0, _test_fd_async_done, &got));
   assert(backlog_store_page_fd_async(bs, 0, _test_fd_async_done, &got2));
   assert(got.calls == 0 && got2.calls == 0);
   assert(!_page_find(bs, 0)->export_map);
   assert(backlog_store_raw_fds_get() == raw_fds);
   _test_rebuilds_wait();
   assert(_page_find(bs, 0)->export_map);
   assert(backlog_store_raw_fds_get() == raw_fds + 1);
   _test_fd_async_check(bs, &got, 0);
   _test_fd_async_check(bs, &got2, 0);

   /* the rebuilt page and the raw head come at once */
   assert(backlog_store_page_fd_async(bs, 0, _test_fd_async_done, &got));
   _test_fd_async_check(bs, &got, 0);
   assert(backlog_store_page_fd_async(bs, 2, _test_fd_async_done, &got));
   _test_fd_async_check(bs, &got, 2);
   assert(!backlog_store_page_fd_async(bs, 3, _test_fd_async_done, &got));
   assert(got.calls == 0);

   /* pop makes page 1 the head again while it is rebuilt: the rebuild is
    * dropped, and the reopened page given */
   assert(backlog_store_page_fd_async(bs, 1, _test_fd_async_done, &got));
   for (i = 0; i <= 88; i++)
     assert(backlog_store_pop(bs));
   assert(backlog_store_count(bs) == 2);
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   assert(got.calls == 0);
   _test_rebuilds_wait();
   _test_fd_async_check(bs, &got, 1);
   assert(backlog_store_raw_fds_get() == raw_fds + 2);
   backlog_store_free(bs);
   assert(backlog_store_raw_fds_get() == 0);

   /* the pages are evicted while they are rebuilt, one closed, one held */
   bs = _test_fd_async_store_new(BACKLOG_STORE_MEMFD, 2 * _TEST_ENTRIES);
   backlog_store_hold(bs, 1);
   assert(backlog_store_page_fd_async(bs, 0, _test_fd_async_done, &got));
   assert(backlog_store_page_fd_async(bs, 1, _test_fd_async_done, &got2));
   _test_pages_fill(bs, 2 * _TEST_ENTRIES + 88, 2 * _TEST_ENTRIES);
   assert(backlog_store_first_id(bs) >= 2);
   _test_rebuilds_wait();
   assert(got.calls == 1 && got.fd == -1);
   assert(got2.calls == 1 && got2.fd == -1);
   got.calls = got2.calls = 0;
   backlog_store_release(bs, 1);
   assert(!bs->detached);
   backlog_store_free(bs);

   /* a held page rebuilt under fd pressure keeps its memfd */
   bs = _test_fd_async_store_new(BACKLOG_STORE_MEMFD, _TEST_SCROLLBACK);
   backlog_store_hold(bs, 0);
   backlog_store_fd_budget_set(0);
   assert(backlog_store_page_fd_async(bs, 0, _test_fd_async_done, &got));
   _test_rebuilds_wait();
   backlog_store_maintain(bs, ecore_time_get());
   assert(_page_find(bs, 0)->export_map);
   _test_fd_async_check(bs, &got, 0);
   backlog_store_fd_budget_set(UINT32_MAX);
   _test_jobs_wait(bs);
   backlog_store_free(bs);

   /* the store goes first: done is never called */
   bs = _test_fd_async_store_new(BACKLOG_STORE_MEMFD, _TEST_SCROLLBACK);
   assert(backlog_store_page_fd_async(bs, 0, _test_fd_async_done, &got));
   assert(backlog_store_page_fd_async(bs, 1, _test_fd_async_done, &got2));
   backlog_store_free(bs);
   _test_rebuilds_wait();
   assert(got.calls == 0 && got2.calls == 0);

   /* an ANON store has no memfd to give */
   bs = _test_fd_async_store_new(BACKLOG_STORE_ANON, _TEST_SCROLLBACK);
   assert(backlog_store_page_fd_async(bs, 0, _test_fd_async_done, &got));
   assert(got.calls == 1 && got.fd == -1);
   backlog_store_free(bs);

   assert(backlog_store_raw_fds_get() == 0);
   assert(_test_fd_count() == fds);
   ecore_shutdown();
#endif
   return 0;
}

#if defined(__linux__)
static void
_test_fd_sealed_check(int fd, size_t page_size)
{
   const int wanted = F_SEAL_SHRINK | F_SEAL_GROW;
   void *map;

   assert(fd >= 0);
   assert((fcntl(fd, F_GET_SEALS) & wanted) == wanted);
   assert(ftruncate(fd, page_size - 4096) < 0 && errno == EPERM);
   assert(ftruncate(fd, page_size + 4096) < 0 && errno == EPERM);
# if defined(F_SEAL_FUTURE_WRITE)
   if (!(fcntl(fd, F_GET_SEALS) & F_SEAL_FUTURE_WRITE))
     return;
   map = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   assert(map == MAP_FAILED && errno == EPERM);
   assert(pwrite(fd, "x", 1, 0) < 0 && errno == EPERM);
   map = mmap(NULL, page_size, PROT_READ, MAP_SHARED, fd, 0);
   assert(map != MAP_FAILED);
   assert(mprotect(map, page_size, PROT_READ | PROT_WRITE) < 0);
   munmap(map, page_size);
# else
   (void)map;
# endif
}
#endif

/* Test: the memfds of a MEMFD store cannot be shrunk, grown or written to
 * by a peer holding them, whether they are raw pages, exports, or pages
 * rebuilt on a thread, as a truncated memfd makes the mapping of the others
 * SIGBUS, and the store writes the head while a peer reads it. */
int
tytest_backlog_store_sealed(void)
{
#if defined(__linux__)
   Test_Fd_Async got = { 0, 0, -1 };
   BacklogStore *bs;
   size_t page_size;

   ecore_init();
   bs = _test_fd_async_store_new(BACKLOG_STORE_MEMFD, _TEST_SCROLLBACK);
   page_size = bs->geo.page_size;
   _test_fd_sealed_check(backlog_store_page_fd(bs, 2), page_size);
   _test_fd_sealed_check(backlog_store_page_fd(bs, 0), page_size);
   assert(backlog_store_page_fd_async(bs, 1, _test_fd_async_done, &got));
   _test_rebuilds_wait();
   assert(got.calls == 1);
   _test_fd_sealed_check(got.fd, page_size);
   close(got.fd);
   backlog_store_free(bs);
   ecore_shutdown();
#endif
   return 0;
}

#if defined(__linux__)
/* Whether the mapping at addr is left out of the children fork() makes. */
static Eina_Bool
_test_mapping_dontfork(const void *addr)
{
   FILE *smaps = fopen("/proc/self/smaps", "r");
   unsigned long start, end;
   char line[512];
   Eina_Bool in_mapping = EINA_FALSE, dontfork = EINA_FALSE;

   assert(smaps);
   while (fgets(line, sizeof(line), smaps))
     {
        if (sscanf(line, "%lx-%lx ", &start, &end) == 2)
          in_mapping = ((uintptr_t)addr >= start && (uintptr_t)addr < end);
        else if (in_mapping && !strncmp(line, "VmFlags:", 8))
          {
             dontfork = (strstr(line, " dc") != NULL);
             break;
          }
     }
   fclose(smaps);
   return dontfork;
}
#endif

/* Test: what termpty asks of an in-process store. Its scrollback changes
 * without changing its pages, its newest entry is read from its own state,
 * a page written to drops its compressed copy, and it counts the memory its
 * pages use. Its pages are not inherited by the shell termpty forks. */
int
tytest_backlog_store_termpty(void)
{
   const TermSrvBacklogPage *page;
   BacklogStore *bs;
   const void *spare;
   BacklogStorePage *p;
   Termcell row[TEST_ROW_W], *cells;
   uint32_t w = 0, page_id = 0;
   size_t raw_bytes;

   ecore_init();
   bs = backlog_store_new("test", BACKLOG_STORE_ANON, 4000);
   assert(bs);
   assert(backlog_store_geometry(bs)->entries_per_page == 256);
   assert(backlog_store_geometry(bs)->max_entries == 4096);
   assert(!backlog_store_newest_get(bs, &w, &page_id));

   /* the newest entry, new then extended in place */
   _test_row_fill(row, TEST_ROW_W, 'a');
   assert(backlog_store_append(bs, row, TEST_ROW_W, EINA_FALSE, EINA_TRUE, NULL));
   cells = backlog_store_newest_get(bs, &w, &page_id);
   assert(cells && w == TEST_ROW_W && page_id == 0);
   assert(cells[0].codepoint == 'a');
   _test_row_fill(row, TEST_ROW_W, 'A');
   assert(backlog_store_append(bs, row, 3, EINA_TRUE, EINA_TRUE, NULL));
   assert(backlog_store_newest_get(bs, &w, &page_id) == cells);
   assert(w == TEST_ROW_W + 3 && cells[TEST_ROW_W].codepoint == 'A');
   assert(backlog_store_pop(bs));
   assert(!backlog_store_newest_get(bs, &w, &page_id));
#if defined(__linux__)
   assert(_test_mapping_dontfork(_page_find(bs, 0)->header));
#endif

   /* a larger scrollback keeps everything, a smaller one whole pages */
   _test_pages_fill(bs, 0, 3000);
   assert(backlog_store_count(bs) == 12);
   backlog_store_scrollback_set(bs, 5000);
   assert(backlog_store_geometry(bs)->entries_per_page == 256);
   assert(backlog_store_geometry(bs)->max_entries == 5120);
   assert(backlog_store_first_id(bs) == 0 && bs->total_entries == 3000);
   backlog_store_scrollback_set(bs, 100);
   assert(backlog_store_geometry(bs)->entries_per_page == 256);
   assert(backlog_store_geometry(bs)->max_entries == 256);
   assert(bs->total_entries >= 256 && bs->total_entries < 512);
   assert(backlog_store_first_id(bs) == 10);
   cells = backlog_store_newest_get(bs, &w, &page_id);
   assert(cells && page_id == 11 && w == TEST_ROW_W);

   /* the bytes in use: headers and the cells of raw pages, and of the
    * spare, the first page evicted */
   assert(bs->spare);
   raw_bytes = 3 * bs->geo.header_size +
      (bs->total_entries + 256) * TEST_ROW_W * sizeof(Termcell);
   assert(backlog_store_memory_get(bs) == raw_bytes);

   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   _test_jobs_wait(bs);
   p = _page_find(bs, 10);
   assert(p->state == PAGE_COMPRESSED);
   assert(backlog_store_memory_get(bs) < raw_bytes);

   /* writing to the rebuilt page makes it the page itself, raw again */
   page = backlog_store_page_get(bs, 10);
   assert(page && page == p->export_map);
   assert(backlog_store_memory_get(bs) >= raw_bytes);
   cells = (Termcell *)_page_cells((TermSrvBacklogPage *)page,
                                   page->header_size);
   cells[0].codepoint = 'Z';
   backlog_store_page_dirty(bs, 10);
   assert(p->state == PAGE_RAW && !p->blob && !p->export_map);
   assert(p->header == page);
   assert(backlog_store_memory_get(bs) == raw_bytes);
   backlog_store_maintain(bs, ecore_time_get() + 1.0);
   assert(eina_list_count(bs->jobs) == 0);
   backlog_store_maintain(bs, ecore_time_get() + 6.0);
   _test_jobs_wait(bs);
   assert(p->state == PAGE_COMPRESSED);
   page = backlog_store_page_get(bs, 10);
   cells = (Termcell *)_page_cells((TermSrvBacklogPage *)page,
                                   page->header_size);
   assert(cells[0].codepoint == 'Z');

   /* a raw page, and unknown ones, are left as they are */
   backlog_store_page_dirty(bs, 11);
   assert(_page_find(bs, 11)->state == PAGE_RAW);
   backlog_store_page_dirty(bs, 3);
   backlog_store_page_dirty(bs, 42);

   backlog_store_free(bs);

   /* the mapping of an evicted page is the next page's, header cleared */
   bs = backlog_store_new("test", BACKLOG_STORE_ANON, 100);
   assert(bs && bs->geo.entries_per_page == 64);
   _test_pages_fill(bs, 0, 3 * 64);
   assert(backlog_store_first_id(bs) == 1 && bs->spare);
   assert(backlog_store_memory_get(bs) == 3 * bs->geo.header_size +
          3 * 64 * TEST_ROW_W * sizeof(Termcell));
   spare = bs->spare;
   _test_pages_fill(bs, 0, 1);
   assert(backlog_store_first_id(bs) == 1 && !bs->spare);
   assert(backlog_store_memory_get(bs) == 3 * bs->geo.header_size +
          (2 * 64 + 1) * TEST_ROW_W * sizeof(Termcell));
   page = backlog_store_page_get(bs, 3);
   assert(page == spare);
   assert(page->page_id == 3 && page->magic == TERMSRV_BACKLOG_MAGIC);
   assert(atomic_load(&page->num_entries) == 1);
   assert(atomic_load(&page->generation) == 0);
   assert(_test_off(page)[1] == 0 && atomic_load(&_test_w(page)[1]) == 0);
   /* a head that pop parked keeps its header */
   assert(backlog_store_pop(bs) && backlog_store_pop(bs));
   assert(backlog_store_count(bs) == 2 && bs->parked == 1);
   assert(backlog_store_memory_get(bs) == 3 * bs->geo.header_size +
          (2 * 64 - 1) * TEST_ROW_W * sizeof(Termcell));
   backlog_store_free(bs);

#if defined(__linux__)
   /* clients may still map the memfd of an evicted page */
   bs = _test_store_new(BACKLOG_STORE_MEMFD, 256);
   _test_pages_fill(bs, 0, 600);
   assert(backlog_store_first_id(bs) > 0);
   assert(!bs->spare);
   backlog_store_free(bs);
#endif
   ecore_shutdown();
   return 0;
}

/* Test: a row the store could not take ends the entry it would have
 * continued: the next row starts a new one, however it was asked to join,
 * and the rows after it join again. */
static void
_test_append_fail(BacklogStoreBacking backing)
{
   Termcell row[TEST_ROW_W], *cells;
   BacklogStore *bs;
   uint32_t w, page_id = 0;
   int mode;

   for (mode = BACKLOG_STORE_EXTEND; mode <= BACKLOG_STORE_EXTEND_WRAPPED;
        mode++)
     {
        bs = _test_store_new(backing, 4 * _TEST_ENTRIES);
        _test_pages_fill(bs, 0, _TEST_ENTRIES);
        assert(backlog_store_count(bs) == 1);

        /* the page is full: the next entry needs a page, which fails */
        _test_row_fill(row, TEST_ROW_W, 'A');
        backlog_store_test_fail_next_page();
        assert(!backlog_store_append(bs, row, TEST_ROW_W, BACKLOG_STORE_NEW,
                                     EINA_TRUE, NULL));
        assert(backlog_store_count(bs) == 1);

        /* the entry before it wraps onto the row that was lost, not onto
         * this one */
        cells = backlog_store_newest_get(bs, &w, &page_id);
        cells[w - 1].att.autowrapped = 1;
        row[2].att.autowrapped = 1;
        assert(backlog_store_append(bs, row, 3, mode, EINA_TRUE, NULL));
        assert(backlog_store_count(bs) == 2);
        assert(bs->pages[0].widths[_TEST_ENTRIES - 1] == TEST_ROW_W);
        cells = backlog_store_newest_get(bs, &w, &page_id);
        assert(w == 3 && page_id == 1 && cells[0].codepoint == 'A');
        assert(bs->total_entries == _TEST_ENTRIES + 1);

        /* only that one row: the next joins as asked */
        assert(backlog_store_append(bs, row, 2, mode, EINA_TRUE, NULL));
        cells = backlog_store_newest_get(bs, &w, &page_id);
        assert(w == 5 && bs->total_entries == _TEST_ENTRIES + 1);
        backlog_store_free(bs);
     }

   /* a pop forgets it: the entry that is the newest then is the one the
    * caller chose to continue */
   bs = _test_store_new(backing, 4 * _TEST_ENTRIES);
   _test_pages_fill(bs, 0, _TEST_ENTRIES);
   _test_row_fill(row, TEST_ROW_W, 'A');
   backlog_store_test_fail_next_page();
   assert(!backlog_store_append(bs, row, TEST_ROW_W, BACKLOG_STORE_NEW,
                                EINA_TRUE, NULL));
   assert(backlog_store_pop(bs));
   assert(backlog_store_append(bs, row, 3, BACKLOG_STORE_EXTEND, EINA_TRUE,
                               NULL));
   cells = backlog_store_newest_get(bs, &w, &page_id);
   assert(w == TEST_ROW_W + 3 && bs->total_entries == _TEST_ENTRIES - 1);
   backlog_store_free(bs);

   /* a pop that finds nothing to take changes nothing */
   bs = _test_store_new(backing, 4 * _TEST_ENTRIES);
   backlog_store_test_fail_next_page();
   assert(!backlog_store_append(bs, row, TEST_ROW_W, BACKLOG_STORE_NEW,
                                EINA_TRUE, NULL));
   assert(!backlog_store_pop(bs));
   assert(backlog_store_append(bs, row, 2, BACKLOG_STORE_NEW, EINA_TRUE,
                               NULL));
   assert(backlog_store_append(bs, row, 2, BACKLOG_STORE_EXTEND, EINA_TRUE,
                               NULL));
   assert(bs->total_entries == 1);
   backlog_store_free(bs);
}

static void
_test_append_links_row(Termcell *row, uint16_t first, uint16_t second)
{
   memset(row, 0, 4 * sizeof(*row));
   row[0].codepoint = 'a';
   row[0].att.link_id = 3;
   row[1].codepoint = 'b';
   row[1].att.link_id = first;
   row[2].codepoint = 'c';
   row[2].att.link_id = second;
   row[3].codepoint = 'd';
}

/* Test: a row whose links the store could not count is lost whole, along
 * with the links it had counted, and ends the entry it would have
 * continued. */
static void
_test_append_fail_links(BacklogStoreBacking backing)
{
   Test_Links links = { { 0 }, 0, 0 };
   BacklogStore *bs = _test_links_store_new(backing, 4 * _TEST_ENTRIES,
                                            &links);
   Termcell row[4];
   uint32_t w, page_id;

   _test_append_links_row(row, 5, 5);
   assert(backlog_store_append(bs, row, 4, BACKLOG_STORE_NEW, EINA_TRUE,
                               NULL));

   /* in the entry that grows: 3 is counted, then 7 fails */
   _test_append_links_row(row, 7, 7);
   backlog_store_test_fail_next_refs();
   assert(!backlog_store_append(bs, row, 4, BACKLOG_STORE_EXTEND, EINA_TRUE,
                                NULL));
   assert(backlog_store_append(bs, row, 4, BACKLOG_STORE_EXTEND, EINA_TRUE,
                               NULL));
   assert(backlog_store_newest_get(bs, &w, &page_id) && w == 4);
   assert(bs->total_entries == 2);

   /* in a new one */
   _test_append_links_row(row, 9, 9);
   backlog_store_test_fail_next_refs();
   assert(!backlog_store_append(bs, row, 4, BACKLOG_STORE_NEW, EINA_TRUE,
                                NULL));
   assert(backlog_store_append(bs, row, 4, BACKLOG_STORE_EXTEND, EINA_TRUE,
                               NULL));
   assert(backlog_store_newest_get(bs, &w, &page_id) && w == 4);
   assert(bs->total_entries == 3);

   backlog_store_free(bs);
   assert(links.total[3] == 3 && links.total[5] == 2 &&
          links.total[7] == 2 && links.total[9] == 2);
}

int
tytest_backlog_store_append_fail(void)
{
   _test_backings_run(_test_append_fail);
   _test_backings_run(_test_append_fail_links);
   return 0;
}

#define TEST_HEAD_ROW_W   100
#define TEST_HEAD_ENTRIES 200

static void
_test_head_row(Termcell *row, uint32_t entry)
{
   _test_row_fill(row, TEST_HEAD_ROW_W, entry * TEST_HEAD_ROW_W);
}

static void
_test_head_fill(BacklogStore *bs, uint32_t first, uint32_t count)
{
   Termcell row[TEST_HEAD_ROW_W];
   uint32_t i;

   for (i = first; i < first + count; i++)
     {
        _test_head_row(row, i);
        assert(backlog_store_append(bs, row, TEST_HEAD_ROW_W,
                                    BACKLOG_STORE_NEW, EINA_TRUE, NULL));
     }
}

/* Compare the entries [first, first + count) of page 0 with the rows
 * _test_head_fill() stored. */
static void
_test_head_entries_check(const TermSrvBacklogPage *page, uint32_t first,
                         uint32_t count)
{
   const TermSrvCell *cells = _test_page_cells(page);
   Termcell row[TEST_HEAD_ROW_W];
   uint32_t i;

   assert(page->page_id == 0);
   for (i = first; i < first + count; i++)
     {
        _test_head_row(row, i);
        assert(_test_off(page)[i] == i * TEST_HEAD_ROW_W);
        assert(atomic_load(&_test_w(page)[i]) == TEST_HEAD_ROW_W);
        assert(!memcmp(&cells[_test_off(page)[i]], row, sizeof(row)));
     }
}

static void
_test_head_rows_check(const TermSrvBacklogPage *page, uint32_t count)
{
   assert(atomic_load(&page->num_entries) == count);
   _test_head_entries_check(page, 0, count);
}

/* Get the head, wait for its restore if that started one, and compare it
 * with what _test_head_fill() stored: the restore keeps its mapping. */
static void
_test_head_check(BacklogStore *bs, uint32_t count)
{
   const TermSrvBacklogPage *page = backlog_store_page_get(bs, 0);

   assert(page);
   _test_restores_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(backlog_store_page_get(bs, 0) == page);
   _test_head_rows_check(page, count);
}

static void
_test_head_tail_check(const BacklogStore *bs, uint32_t entry)
{
   Termcell row[TEST_HEAD_ROW_W];
   const Termcell *tail;
   uint32_t w;

   tail = backlog_store_head_tail_get(bs, &w);
   _test_head_row(row, entry);
   assert(tail && (w == TEST_HEAD_ROW_W));
   assert(!memcmp(tail, row, sizeof(row)));
}

/* Run maintain as it would when it sees the last appends, then once
 * nothing was appended for BACKLOG_QUIET_SECONDS, and wait for the head of
 * a single page store to be compressed. */
static void
_test_head_compress(BacklogStore *bs)
{
   double now = ecore_loop_time_get();

   assert(backlog_store_count(bs) == 1);
   backlog_store_maintain(bs, now);
   assert(!bs->jobs);
   backlog_store_maintain(bs, now + BACKLOG_QUIET_SECONDS);
   assert(eina_list_count(bs->jobs) == 1);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
}

/* Test: the head that nobody holds is compressed like a sealed page once
 * nothing was appended to it for BACKLOG_QUIET_SECONDS, but for its newest
 * entry, which stays readable. A held head, a head appended to lately or
 * holding only one entry, and a head too small to shrink stay raw; the
 * last is compressed once it grew. Asking for the compressed head gives
 * it back raw, without a rebuild. */
int
tytest_backlog_store_head_compress(void)
{
   BacklogStore *bs;
   uint32_t w;
   size_t raw_size;
   double now;

   ecore_init();
   bs = backlog_store_new("test", BACKLOG_STORE_ANON, _TEST_SCROLLBACK);
   assert(bs);
   assert(!backlog_store_head_tail_get(bs, &w) && (w == 0));
   _test_head_fill(bs, 0, TEST_HEAD_ENTRIES);
   _test_head_tail_check(bs, TEST_HEAD_ENTRIES - 1);
   raw_size = backlog_store_memory_get(bs);
   now = ecore_loop_time_get();

   backlog_store_maintain(bs, now);
   backlog_store_maintain(bs, now + BACKLOG_QUIET_SECONDS - 1.0);
   assert(!bs->jobs);
   backlog_store_hold(bs, 0);
   backlog_store_maintain(bs, now + BACKLOG_QUIET_SECONDS);
   assert(!bs->jobs);
   backlog_store_release(bs, 0);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   _test_head_compress(bs);
   assert(backlog_store_memory_get(bs) < raw_size);
   _test_head_tail_check(bs, TEST_HEAD_ENTRIES - 1);

   assert(!backlog_store_page_ready(bs, 0));
   _test_head_check(bs, TEST_HEAD_ENTRIES);
   assert(!bs->rebuilds);
   assert(!_page_find(bs, 0)->export_map);
   assert(backlog_store_memory_get(bs) == raw_size);
   _test_head_tail_check(bs, TEST_HEAD_ENTRIES - 1);
   /* a restore is activity: the head is not compressed again at once */
   assert(bs->appended);
   now = ecore_loop_time_get();
   backlog_store_maintain(bs, now);
   backlog_store_maintain(bs, now + BACKLOG_QUIET_SECONDS - 1.0);
   assert(!bs->jobs);
   backlog_store_maintain(bs, now + BACKLOG_QUIET_SECONDS);
   assert(eina_list_count(bs->jobs) == 1);
   _test_jobs_wait(bs);
   backlog_store_free(bs);

   /* nothing to compress but the newest entry */
   bs = backlog_store_new("test", BACKLOG_STORE_ANON, _TEST_SCROLLBACK);
   assert(bs);
   _test_head_fill(bs, 0, 1);
   now = ecore_loop_time_get();
   backlog_store_maintain(bs, now);
   backlog_store_maintain(bs, now + 600.0);
   assert(!bs->jobs);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   backlog_store_free(bs);

   /* too small to be worth it, until it grew */
   bs = backlog_store_new("test", BACKLOG_STORE_ANON, _TEST_SCROLLBACK);
   assert(bs);
   _test_head_fill(bs, 0, 2);
   now = ecore_loop_time_get();
   backlog_store_maintain(bs, now);
   backlog_store_maintain(bs, now + BACKLOG_QUIET_SECONDS);
   assert(!bs->jobs);
   _test_head_fill(bs, 2, TEST_HEAD_ENTRIES - 2);
   _test_head_compress(bs);
   _test_head_tail_check(bs, TEST_HEAD_ENTRIES - 1);
   _test_head_check(bs, TEST_HEAD_ENTRIES);
   backlog_store_free(bs);
   ecore_shutdown();
   return 0;
}

/* Test: compressing the head of a MEMFD store closes its memfd, and a
 * client asking for the head, at once or on a thread, gets the head
 * itself back raw, with a memfd of its own, never a rebuilt copy. Over the
 * memfd budget, a quiet head is relieved too, and copied as it is when it
 * does not shrink. */
int
tytest_backlog_store_head_compress_memfd(void)
{
#if defined(__linux__)
   Test_Fd_Async got = { 0, 0, -1 };
   const TermSrvBacklogPage *client;
   BacklogStorePage *page;
   BacklogStore *bs;
   Termcell row[TEST_ROW_W];
   uint32_t raw_fds, i;
   size_t raw_size;
   double now;
   int fd;

   ecore_init();
   bs = backlog_store_new("test", BACKLOG_STORE_MEMFD, _TEST_SCROLLBACK);
   assert(bs);
   _test_head_fill(bs, 0, TEST_HEAD_ENTRIES);
   raw_fds = backlog_store_raw_fds_get();
   raw_size = backlog_store_memory_get(bs);
   now = ecore_loop_time_get();

   backlog_store_maintain(bs, now);
   backlog_store_maintain(bs, now + BACKLOG_QUIET_SECONDS - 1.0);
   assert(!bs->jobs);
   backlog_store_hold(bs, 0);
   backlog_store_maintain(bs, now + BACKLOG_QUIET_SECONDS);
   assert(!bs->jobs);
   backlog_store_release(bs, 0);
   _test_head_compress(bs);
   assert(backlog_store_raw_fds_get() == raw_fds - 1);
   assert(backlog_store_memory_get(bs) < raw_size);
   _test_head_tail_check(bs, TEST_HEAD_ENTRIES - 1);

   fd = backlog_store_page_fd(bs, 0);
   page = _page_find(bs, 0);
   assert(fd >= 0);
   assert((page->state == PAGE_RAW) && (page->fd == fd));
   assert(!page->export_map && (page->export_fd < 0));
   assert(backlog_store_raw_fds_get() == raw_fds);
   client = mmap(NULL, bs->geo.page_size, PROT_READ, MAP_SHARED, fd, 0);
   assert(client != MAP_FAILED);
   _test_head_rows_check(client, TEST_HEAD_ENTRIES);
   munmap((void *)client, bs->geo.page_size);
   _test_head_check(bs, TEST_HEAD_ENTRIES);

   _test_head_compress(bs);
   assert(backlog_store_page_fd_async(bs, 0, _test_fd_async_done, &got));
   assert(got.calls == 0);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   assert(!bs->rebuilds);
   _test_restores_wait(bs);
   assert((got.calls == 1) && (got.fd >= 0));
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(backlog_store_raw_fds_get() == raw_fds);
   client = mmap(NULL, bs->geo.page_size, PROT_READ, MAP_SHARED, got.fd, 0);
   assert(client != MAP_FAILED);
   _test_head_rows_check(client, TEST_HEAD_ENTRIES);
   munmap((void *)client, bs->geo.page_size);
   close(got.fd);
   backlog_store_free(bs);
   assert(backlog_store_raw_fds_get() == 0);

   /* over the memfd budget, a quiet head that does not shrink is copied
    * as it is, its newest entry kept aside */
   bs = backlog_store_new("test", BACKLOG_STORE_MEMFD, _TEST_SCROLLBACK);
   assert(bs);
   for (i = 0; i < _TEST_ENTRIES - 1; i++)
     {
        _test_budget_row(row, 0, i);
        assert(backlog_store_append(bs, row, TEST_ROW_W, BACKLOG_STORE_NEW,
                                    EINA_FALSE, NULL));
     }
   assert(backlog_store_count(bs) == 1);
   now = ecore_loop_time_get();
   backlog_store_maintain(bs, now);
   assert(!bs->jobs);
   /* the memfd budget runs on the loop clock, not on maintain's now */
   bs->last_append -= BACKLOG_QUIET_SECONDS;
   backlog_store_fd_budget_set(0);
   backlog_store_maintain(bs, now);
   assert(eina_list_count(bs->jobs) == 1);
   _test_jobs_wait(NULL);
   page = _page_find(bs, 0);
   assert((page->state == PAGE_COMPRESSED) && page->stored_raw);
   assert(page->tail);
   assert(backlog_store_raw_fds_get() == 0);
   backlog_store_fd_budget_set(UINT32_MAX);
   _test_budget_check(bs, 0, 0);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(atomic_load(&backlog_store_page_get(bs, 0)->num_entries) ==
          _TEST_ENTRIES - 1);
   backlog_store_free(bs);
   assert(backlog_store_raw_fds_get() == 0);
   ecore_shutdown();
#endif
   return 0;
}

/* Test: an append to a compressed head restores it in place: the new
 * entry follows the others, which come back as they were. */
static void
_test_head_compressed_append(BacklogStoreBacking backing)
{
   BacklogStore *bs;

   ecore_init();
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   _test_head_fill(bs, 0, TEST_HEAD_ENTRIES);
   _test_head_compress(bs);
   _test_head_fill(bs, TEST_HEAD_ENTRIES, 1);
   assert(backlog_store_count(bs) == 1);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   _test_head_check(bs, TEST_HEAD_ENTRIES + 1);
   _test_head_tail_check(bs, TEST_HEAD_ENTRIES);

   /* without a mapping to restore it into, it is restored at once */
   _test_head_compress(bs);
   backlog_store_test_fail_next_page();
   _test_head_fill(bs, TEST_HEAD_ENTRIES + 1, 1);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(!bs->restores);
   _test_head_check(bs, TEST_HEAD_ENTRIES + 2);
   backlog_store_free(bs);
   ecore_shutdown();
}

int
tytest_backlog_store_head_compressed_append(void)
{
   _test_backings_run(_test_head_compressed_append);
   return 0;
}

/* Test: a wrapped newest entry of a compressed head is extended by the
 * next row, right after its cells; one that does not wrap is not. */
static void
_test_head_compressed_extend(BacklogStoreBacking backing)
{
   const TermSrvBacklogPage *page;
   const TermSrvCell *cells;
   const Termcell *tail;
   BacklogStore *bs;
   Termcell row[TEST_HEAD_ROW_W];
   uint32_t i, w, off, last = TEST_HEAD_ENTRIES - 1;

   ecore_init();
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   _test_head_fill(bs, 0, last);
   _test_head_row(row, last);
   row[TEST_HEAD_ROW_W - 1].att.autowrapped = 1;
   assert(backlog_store_append(bs, row, TEST_HEAD_ROW_W, BACKLOG_STORE_NEW,
                               EINA_TRUE, NULL));
   _test_head_compress(bs);
   tail = backlog_store_head_tail_get(bs, &w);
   assert(tail && (w == TEST_HEAD_ROW_W));
   assert(tail[TEST_HEAD_ROW_W - 1].att.autowrapped);

   _test_row_fill(row, 20, 'A');
   assert(backlog_store_append(bs, row, 20, BACKLOG_STORE_EXTEND_WRAPPED,
                               EINA_TRUE, NULL));
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   _test_restores_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   page = backlog_store_page_get(bs, 0);
   assert(page);
   assert(atomic_load(&page->num_entries) == TEST_HEAD_ENTRIES);
   assert(atomic_load(&_test_w(page)[last]) == TEST_HEAD_ROW_W + 20);
   cells = _test_page_cells(page);
   off = _test_off(page)[last];
   assert(off == last * TEST_HEAD_ROW_W);
   for (i = 0; i < TEST_HEAD_ROW_W; i++)
     assert(cells[off + i].codepoint == last * TEST_HEAD_ROW_W + i);
   for (i = 0; i < 20; i++)
     assert(cells[off + TEST_HEAD_ROW_W + i].codepoint == 'A' + i);
   assert(cells[_test_off(page)[last - 1]].codepoint ==
          (last - 1) * TEST_HEAD_ROW_W);

   _test_head_compress(bs);
   assert(backlog_store_append(bs, row, 20, BACKLOG_STORE_EXTEND_WRAPPED,
                               EINA_TRUE, NULL));
   page = backlog_store_page_get(bs, 0);
   assert(page);
   assert(atomic_load(&page->num_entries) == TEST_HEAD_ENTRIES + 1);
   assert(atomic_load(&_test_w(page)[last]) == TEST_HEAD_ROW_W + 20);
   assert(atomic_load(&_test_w(page)[last + 1]) == 20);
   backlog_store_free(bs);
   ecore_shutdown();
}

int
tytest_backlog_store_head_compressed_extend(void)
{
   _test_backings_run(_test_head_compressed_extend);
   return 0;
}

/* Test: pop and page_dirty on a compressed head restore it first, as they
 * do on a head being restored, whose restore has not run yet: pop then
 * takes the newest entry back, and the one before is the newest. */
static void
_test_head_compressed_pop(BacklogStoreBacking backing)
{
   Test_Blockers blockers;
   BacklogStore *bs;

   ecore_init();
   bs = backlog_store_new("test", backing, _TEST_SCROLLBACK);
   assert(bs);
   _test_head_fill(bs, 0, TEST_HEAD_ENTRIES);
   _test_head_compress(bs);
   assert(backlog_store_pop(bs));
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(_page_find(bs, 0)->entries == TEST_HEAD_ENTRIES - 1);
   _test_head_tail_check(bs, TEST_HEAD_ENTRIES - 2);
   _test_head_check(bs, TEST_HEAD_ENTRIES - 1);

   _test_head_compress(bs);
   backlog_store_page_dirty(bs, 0);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   _test_head_check(bs, TEST_HEAD_ENTRIES - 1);
   _test_head_fill(bs, TEST_HEAD_ENTRIES - 1, 2);
   _test_head_check(bs, TEST_HEAD_ENTRIES + 1);

   _test_head_compress(bs);
   _test_blockers_start(&blockers);
   _test_head_fill(bs, TEST_HEAD_ENTRIES + 1, 1);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   assert(backlog_store_pop(bs));
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(_page_find(bs, 0)->entries == TEST_HEAD_ENTRIES + 1);
   _test_head_tail_check(bs, TEST_HEAD_ENTRIES);
   _test_head_rows_check(backlog_store_page_get(bs, 0),
                         TEST_HEAD_ENTRIES + 1);
   _test_blockers_end(&blockers);
   _test_restores_wait(NULL);
   _test_head_check(bs, TEST_HEAD_ENTRIES + 1);

   _test_head_compress(bs);
   _test_blockers_start(&blockers);
   _test_head_fill(bs, TEST_HEAD_ENTRIES + 1, 1);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   backlog_store_page_dirty(bs, 0);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   _test_head_rows_check(backlog_store_page_get(bs, 0),
                         TEST_HEAD_ENTRIES + 2);
   _test_blockers_end(&blockers);
   _test_restores_wait(NULL);
   _test_head_check(bs, TEST_HEAD_ENTRIES + 2);
   backlog_store_free(bs);
   ecore_shutdown();
}

int
tytest_backlog_store_head_compressed_pop(void)
{
   _test_backings_run(_test_head_compressed_pop);
   return 0;
}

/* 32768 entries of scrollback make pages of 2048 entries */
#define TEST_RESTORE_SCROLLBACK 32768u
#define TEST_RESTORE_ENTRIES    2000u
#define TEST_RESTORE_BIG_W      5000u

/* A single page store whose head holds TEST_RESTORE_ENTRIES entries of
 * _test_head_fill(), compressed. */
static BacklogStore *
_test_restore_store_new(BacklogStoreBacking backing)
{
   BacklogStore *bs = backlog_store_new("test", backing,
                                        TEST_RESTORE_SCROLLBACK);

   assert(bs);
   assert(bs->geo.entries_per_page > TEST_RESTORE_ENTRIES);
   _test_head_fill(bs, 0, TEST_RESTORE_ENTRIES);
   _test_head_compress(bs);
   return bs;
}

static void
_test_big_row(Termcell *row, uint32_t k)
{
   _test_row_fill(row, TEST_RESTORE_BIG_W, 0x100000 + k * TEST_RESTORE_BIG_W);
}

/* Compare the count entries of TEST_RESTORE_BIG_W cells that follow the
 * TEST_RESTORE_ENTRIES of the head with _test_big_row(). */
static void
_test_big_rows_check(const TermSrvBacklogPage *page, uint32_t count)
{
   const TermSrvCell *cells = _test_page_cells(page);
   uint32_t i, j, entry, off;

   for (i = 0; i < count; i++)
     {
        entry = TEST_RESTORE_ENTRIES + i;
        off = _test_off(page)[entry];
        assert(off == TEST_RESTORE_ENTRIES * TEST_HEAD_ROW_W +
               i * TEST_RESTORE_BIG_W);
        assert(atomic_load(&_test_w(page)[entry]) == TEST_RESTORE_BIG_W);
        for (j = 0; j < TEST_RESTORE_BIG_W; j++)
          assert(cells[off + j].codepoint ==
                 0x100000 + i * TEST_RESTORE_BIG_W + j);
     }
}

/* Test: an append to a compressed head returns before its restore ran:
 * the newest entry, written back at once, and the new one are readable
 * through the head's mapping, the entries before only once the restore
 * ended, into that same mapping. */
static void
_test_head_restore_async(BacklogStoreBacking backing)
{
   const uint32_t n = TEST_RESTORE_ENTRIES;
   const TermSrvBacklogPage *mapped;
   Test_Blockers blockers;
   BacklogStore *bs;
   Termcell *newest;
   uint32_t w, page_id;

   ecore_init();
   bs = _test_restore_store_new(backing);
   _test_blockers_start(&blockers);
   _test_head_fill(bs, n, 1);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   assert(!backlog_store_page_ready(bs, 0));
   assert(backlog_store_page_ready_from(bs, 0) == n - 1);
   mapped = backlog_store_page_get(bs, 0);
   assert(mapped && (mapped == _page_find(bs, 0)->header));
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   assert(backlog_store_page_map_size(bs, 0) >=
          bs->geo.header_size + (n + 1) * TEST_HEAD_ROW_W * sizeof(Termcell));
   assert(atomic_load(&mapped->num_entries) == n + 1);
   _test_head_entries_check(mapped, n - 1, 2);
   _test_head_tail_check(bs, n);
   newest = backlog_store_newest_get(bs, &w, &page_id);
   assert((w == TEST_HEAD_ROW_W) && (page_id == 0));
   assert(newest ==
          (Termcell *)_test_page_cells(mapped) + n * TEST_HEAD_ROW_W);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);

   _test_blockers_end(&blockers);
   _test_restores_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(backlog_store_page_ready(bs, 0));
   assert(backlog_store_page_ready_from(bs, 0) == 0);
   assert(backlog_store_page_get(bs, 0) == mapped);
   _test_head_rows_check(mapped, n + 1);
   backlog_store_free(bs);
   ecore_shutdown();
}

int
tytest_backlog_store_head_restore_async(void)
{
   _test_backings_run(_test_head_restore_async);
   return 0;
}

/* Test: appends during a restore grow the head past what it mapped before
 * it was compressed without moving it, and clients of a MEMFD store follow
 * them in the memfd. */
static void
_test_head_restore_flood(BacklogStoreBacking backing)
{
   const TermSrvBacklogPage *mapped = NULL, *client = NULL;
   Test_Blockers blockers;
   BacklogStore *bs;
   Termcell *big;
   size_t old_map_size;
   uint32_t k = 0;

   ecore_init();
   big = malloc(TEST_RESTORE_BIG_W * sizeof(Termcell));
   assert(big);
   bs = _test_restore_store_new(backing);
   old_map_size = _page_find(bs, 0)->map_size;
   _test_blockers_start(&blockers);
   do
     {
        _test_big_row(big, k);
        assert(backlog_store_append(bs, big, TEST_RESTORE_BIG_W,
                                    BACKLOG_STORE_NEW, EINA_TRUE, NULL));
        if (!mapped)
          mapped = _page_find(bs, 0)->header;
        assert(_page_find(bs, 0)->header == mapped);
        assert(_page_find(bs, 0)->state == PAGE_RESTORING);
        k++;
     }
   while (backlog_store_page_map_size(bs, 0) <= old_map_size);
   assert(backlog_store_count(bs) == 1);
   assert(backlog_store_page_get(bs, 0) == mapped);
   assert(atomic_load(&mapped->num_entries) == TEST_RESTORE_ENTRIES + k);
   _test_big_rows_check(mapped, k);
#if defined(__linux__)
   if (backing == BACKLOG_STORE_MEMFD)
     {
        client = mmap(NULL, bs->geo.page_size, PROT_READ, MAP_SHARED,
                      _page_find(bs, 0)->fd, 0);
        assert(client != MAP_FAILED);
        _test_big_rows_check(client, k);
     }
#endif

   _test_blockers_end(&blockers);
   _test_restores_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(backlog_store_page_get(bs, 0) == mapped);
   assert(atomic_load(&mapped->num_entries) == TEST_RESTORE_ENTRIES + k);
   _test_head_entries_check(mapped, 0, TEST_RESTORE_ENTRIES);
   _test_big_rows_check(mapped, k);
   if (client)
     {
        _test_head_entries_check(client, 0, TEST_RESTORE_ENTRIES);
        _test_big_rows_check(client, k);
        munmap((void *)client, bs->geo.page_size);
     }
   backlog_store_free(bs);
   free(big);
   ecore_shutdown();
}

int
tytest_backlog_store_head_restore_flood(void)
{
   _test_backings_run(_test_head_restore_flood);
   return 0;
}

/* Test: a restore maps the whole page, but once it ended only what the
 * head can write stays mapped, as a head that was never compressed; the
 * head then grows as usual. */
static void
_test_head_restore_trim(BacklogStoreBacking backing)
{
   const TermSrvBacklogPage *mapped;
   BacklogStore *bs;
   Termcell *big;
   size_t map_size;

   ecore_init();
   big = malloc(TEST_RESTORE_BIG_W * sizeof(Termcell));
   assert(big);
   bs = _test_restore_store_new(backing);
   map_size = _page_find(bs, 0)->map_size;
   assert(map_size < bs->geo.page_size);
   mapped = backlog_store_page_get(bs, 0);
   assert(mapped);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   assert(backlog_store_page_map_size(bs, 0) == map_size);
#if defined(__linux__)
   assert(_test_range_mapped((const unsigned char *)mapped + map_size,
                             bs->geo.page_size - map_size));
#endif

   _test_restores_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(backlog_store_page_map_size(bs, 0) == map_size);
   assert(_page_find(bs, 0)->map_size == map_size);
#if defined(__linux__)
   assert(_test_range_mapped(mapped, map_size));
   assert(!_test_range_mapped((const unsigned char *)mapped + map_size,
                              bs->geo.page_size - map_size));
   if (backing == BACKLOG_STORE_ANON)
     assert(_test_mapping_dontfork(mapped));
#endif
   _test_head_rows_check(mapped, TEST_RESTORE_ENTRIES);

   _test_big_row(big, 0);
   while (backlog_store_page_map_size(bs, 0) == map_size)
     assert(backlog_store_append(bs, big, TEST_RESTORE_BIG_W,
                                 BACKLOG_STORE_NEW, EINA_TRUE, NULL));
   mapped = backlog_store_page_get(bs, 0);
   assert(mapped);
   _test_head_entries_check(mapped, 0, TEST_RESTORE_ENTRIES);
   _test_big_rows_check(mapped, 1);
   backlog_store_free(bs);
   free(big);
   ecore_shutdown();
}

int
tytest_backlog_store_head_restore_trim(void)
{
   _test_backings_run(_test_head_restore_trim);
   return 0;
}

static uint32_t _test_prefetched_id, _test_prefetched_calls;

static void
_test_prefetched_cb(void *data EINA_UNUSED, uint32_t page_id)
{
   _test_prefetched_id = page_id;
   _test_prefetched_calls++;
}

/* Test: a prefetch, or for a MEMFD store a tymux client, asking for a
 * compressed head starts its restore, and is answered once it ended with
 * the head itself: no rebuilt copy, and the client then follows the
 * appends in the head's memfd. */
static void
_test_head_restore_request(BacklogStoreBacking backing)
{
   Test_Blockers blockers;
   BacklogStore *bs;

   ecore_init();
   bs = _test_restore_store_new(backing);
   backlog_store_prefetch_cb_set(bs, _test_prefetched_cb, NULL);
   _test_prefetched_calls = 0;
   _test_blockers_start(&blockers);
   assert(backlog_store_page_prefetch(bs, 0));
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   assert(backlog_store_page_prefetch(bs, 0));
   assert(eina_list_count(bs->restores) == 1);
   assert(!bs->rebuilds);
   assert(_test_prefetched_calls == 0);
   _test_blockers_end(&blockers);
   _test_restores_wait(bs);
   assert((_test_prefetched_calls == 1) && (_test_prefetched_id == 0));
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(!_page_find(bs, 0)->export_map);
   assert(!backlog_store_page_prefetch(bs, 0));
   _test_head_check(bs, TEST_RESTORE_ENTRIES);

#if defined(__linux__)
   if (backing == BACKLOG_STORE_MEMFD)
     {
        Test_Fd_Async got = { 0, 0, -1 };
        const TermSrvBacklogPage *client;
        struct stat got_st, head_st;

        _test_head_compress(bs);
        _test_blockers_start(&blockers);
        assert(backlog_store_page_fd_async(bs, 0, _test_fd_async_done, &got));
        assert(got.calls == 0);
        assert(_page_find(bs, 0)->state == PAGE_RESTORING);
        assert(!bs->rebuilds);
        _test_blockers_end(&blockers);
        _test_restores_wait(bs);
        assert((got.calls == 1) && (got.page_id == 0) && (got.fd >= 0));
        assert(_page_find(bs, 0)->state == PAGE_RAW);
        assert(fstat(got.fd, &got_st) == 0);
        assert(fstat(backlog_store_page_fd(bs, 0), &head_st) == 0);
        assert((got_st.st_dev == head_st.st_dev) &&
               (got_st.st_ino == head_st.st_ino));
        client = mmap(NULL, bs->geo.page_size, PROT_READ, MAP_SHARED,
                      got.fd, 0);
        assert(client != MAP_FAILED);
        _test_head_rows_check(client, TEST_RESTORE_ENTRIES);
        _test_head_fill(bs, TEST_RESTORE_ENTRIES, 1);
        _test_head_rows_check(client, TEST_RESTORE_ENTRIES + 1);
        munmap((void *)client, bs->geo.page_size);
        close(got.fd);
     }
#endif
   backlog_store_free(bs);
   ecore_shutdown();
}

int
tytest_backlog_store_head_restore_request(void)
{
   _test_backings_run(_test_head_restore_request);
   return 0;
}

/* Test: EXTEND_WRAPPED of a wrapped newest entry, while its head is being
 * restored, extends it in place, after the cells written back, and the
 * restore leaves them alone. */
static void
_test_head_restore_extend(BacklogStoreBacking backing)
{
   const uint32_t last = TEST_RESTORE_ENTRIES - 1;
   const TermSrvBacklogPage *mapped;
   const TermSrvCell *cells;
   Test_Blockers blockers;
   BacklogStore *bs;
   Termcell row[TEST_HEAD_ROW_W];
   uint32_t i, off, pass;

   ecore_init();
   bs = backlog_store_new("test", backing, TEST_RESTORE_SCROLLBACK);
   assert(bs);
   _test_head_fill(bs, 0, last);
   _test_head_row(row, last);
   row[TEST_HEAD_ROW_W - 1].att.autowrapped = 1;
   assert(backlog_store_append(bs, row, TEST_HEAD_ROW_W, BACKLOG_STORE_NEW,
                               EINA_TRUE, NULL));
   _test_head_compress(bs);

   _test_blockers_start(&blockers);
   _test_row_fill(row, 20, 'A');
   assert(backlog_store_append(bs, row, 20, BACKLOG_STORE_EXTEND_WRAPPED,
                               EINA_TRUE, NULL));
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   assert(backlog_store_page_ready_from(bs, 0) == last);
   mapped = backlog_store_page_get(bs, 0);
   assert(mapped);
   for (pass = 0; pass < 2; pass++)
     {
        if (pass == 1)
          {
             _test_blockers_end(&blockers);
             _test_restores_wait(bs);
             assert(_page_find(bs, 0)->state == PAGE_RAW);
             assert(backlog_store_page_get(bs, 0) == mapped);
          }
        assert(atomic_load(&mapped->num_entries) == TEST_RESTORE_ENTRIES);
        assert(atomic_load(&_test_w(mapped)[last]) == TEST_HEAD_ROW_W + 20);
        cells = _test_page_cells(mapped);
        off = _test_off(mapped)[last];
        assert(off == last * TEST_HEAD_ROW_W);
        assert(cells[off + TEST_HEAD_ROW_W - 1].att.autowrapped);
        for (i = 0; i < TEST_HEAD_ROW_W; i++)
          assert(cells[off + i].codepoint == last * TEST_HEAD_ROW_W + i);
        for (i = 0; i < 20; i++)
          assert(cells[off + TEST_HEAD_ROW_W + i].codepoint == 'A' + i);
     }
   _test_head_entries_check(mapped, 0, last);
   backlog_store_free(bs);
   ecore_shutdown();
}

int
tytest_backlog_store_head_restore_extend(void)
{
   _test_backings_run(_test_head_restore_extend);
   return 0;
}

/* Test: a store freed while its head is being restored leaves the mapping
 * to the restore, which ends on its own, whether it had not started yet or
 * was expanding the cells. */
static void
_test_head_restore_free(BacklogStoreBacking backing)
{
   Test_Blockers blockers;
   Eina_Semaphore hold;
   BacklogStore *bs;
   double until;

   ecore_init();
   bs = _test_restore_store_new(backing);
   _test_blockers_start(&blockers);
   _test_head_fill(bs, TEST_RESTORE_ENTRIES, 1);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   assert(_restores_alive == 1);
   backlog_store_free(bs);
   _test_blockers_end(&blockers);
   _test_restores_wait(NULL);

   bs = _test_restore_store_new(backing);
   assert(eina_semaphore_new(&hold, 0));
   atomic_store(&_test_restore_running, 0);
   _test_restore_hold = &hold;
   _test_head_fill(bs, TEST_RESTORE_ENTRIES, 1);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   until = ecore_time_get() + 10.0;
   while (!atomic_load(&_test_restore_running))
     {
        assert(ecore_time_get() < until);
        usleep(100);
     }
   backlog_store_free(bs);
   eina_semaphore_release(&hold, 1);
   _test_restores_wait(NULL);
   _test_restore_hold = NULL;
   eina_semaphore_free(&hold);
   ecore_shutdown();
}

int
tytest_backlog_store_head_restore_free(void)
{
   _test_backings_run(_test_head_restore_free);
   return 0;
}

/* Compare the entries [first, first + count) of the page after the head
 * of _test_head_fill(), which took them from entry first_of_page on. */
static void
_test_head_next_check(const TermSrvBacklogPage *page, uint32_t first_of_page,
                      uint32_t count)
{
   const TermSrvCell *cells = _test_page_cells(page);
   Termcell row[TEST_HEAD_ROW_W];
   uint32_t i;

   assert(page->page_id == 1);
   assert(atomic_load(&page->num_entries) == count);
   for (i = 0; i < count; i++)
     {
        _test_head_row(row, first_of_page + i);
        assert(_test_off(page)[i] == i * TEST_HEAD_ROW_W);
        assert(atomic_load(&_test_w(page)[i]) == TEST_HEAD_ROW_W);
        assert(!memcmp(&cells[_test_off(page)[i]], row, sizeof(row)));
     }
}

/* A store whose compressed head is one entry short of a full page; the
 * restore of the append that fills it is held queued in *blockers. */
static BacklogStore *
_test_restore_full_new(BacklogStoreBacking backing, Test_Blockers *blockers,
                       uint32_t *epp)
{
   BacklogStore *bs = backlog_store_new("test", backing,
                                        TEST_RESTORE_SCROLLBACK);

   assert(bs);
   *epp = bs->geo.entries_per_page;
   _test_head_fill(bs, 0, *epp - 1);
   _test_head_compress(bs);
   _test_blockers_start(blockers);
   _test_head_fill(bs, *epp - 1, 1);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   return bs;
}

/* Test: a head that fills up while it is being restored is sealed as it
 * is, and the next entry starts a new head: the sealed page keeps being
 * restored, is not evicted, compressed or exported meanwhile, is answered
 * once restored, then trimmed and compressed as any sealed page. A pop
 * back into it waits for its restore. */
static void
_test_head_restore_sealed(BacklogStoreBacking backing)
{
   const TermSrvBacklogPage *mapped, *page;
   Test_Blockers blockers;
   BacklogStore *bs;
   size_t map_size;
   uint32_t epp;
#if defined(__linux__)
   Test_Fd_Async got = { 0, 0, -1 };
   struct stat got_st, page_st;
#endif

   ecore_init();
   bs = _test_restore_full_new(backing, &blockers, &epp);
   map_size = _page_find(bs, 0)->map_size;
   mapped = _page_find(bs, 0)->header;
   _test_head_fill(bs, epp, 2);
   assert(backlog_store_count(bs) == 2);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   assert(_page_find(bs, 0)->header == mapped);
   assert(_page_find(bs, 1)->state == PAGE_RAW);
   assert(backlog_store_page_ready_from(bs, 0) == epp - 2);
   assert(backlog_store_page_ready_from(bs, 1) == 0);
   assert(!backlog_store_page_ready(bs, 0));
   assert(backlog_store_page_ready(bs, 1));
   assert(backlog_store_page_get(bs, 0) == mapped);
   assert(atomic_load(&mapped->num_entries) == epp);
   _test_head_entries_check(mapped, epp - 2, 2);
   _test_head_next_check(backlog_store_page_get(bs, 1), epp, 2);
   backlog_store_maintain(bs, ecore_time_get() + 600.0);
   assert(!bs->jobs);
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
#if defined(__linux__)
   if (backing == BACKLOG_STORE_MEMFD)
     {
        assert(backlog_store_page_fd_async(bs, 0, _test_fd_async_done, &got));
        assert(got.calls == 0);
        assert(!bs->rebuilds);
     }
#endif

   _test_blockers_end(&blockers);
   _test_restores_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(backlog_store_page_ready(bs, 0));
   assert(backlog_store_page_ready_from(bs, 0) == 0);
   assert(backlog_store_page_get(bs, 0) == mapped);
   assert(backlog_store_page_map_size(bs, 0) == map_size);
#if defined(__linux__)
   assert(!_test_range_mapped((const unsigned char *)mapped + map_size,
                              bs->geo.page_size - map_size));
   if (backing == BACKLOG_STORE_MEMFD)
     {
        assert((got.calls == 1) && (got.page_id == 0) && (got.fd >= 0));
        assert(fstat(got.fd, &got_st) == 0);
        assert(fstat(backlog_store_page_fd(bs, 0), &page_st) == 0);
        assert((got_st.st_dev == page_st.st_dev) &&
               (got_st.st_ino == page_st.st_ino));
        page = mmap(NULL, bs->geo.page_size, PROT_READ, MAP_SHARED,
                    got.fd, 0);
        assert(page != MAP_FAILED);
        _test_head_rows_check(page, epp);
        munmap((void *)page, bs->geo.page_size);
        close(got.fd);
     }
#endif
   _test_head_rows_check(mapped, epp);
   _test_head_next_check(backlog_store_page_get(bs, 1), epp, 2);

   backlog_store_maintain(bs, ecore_time_get() + 600.0);
   assert(_test_job_find(bs, 0));
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   assert(!_page_find(bs, 0)->tail);
   page = backlog_store_page_get(bs, 0);
   assert(page && (page != mapped));
   _test_head_rows_check(page, epp);
   backlog_store_free(bs);

   /* a pop back into the sealed page takes its restore back */
   bs = _test_restore_full_new(backing, &blockers, &epp);
   _test_head_fill(bs, epp, 1);
   assert(backlog_store_count(bs) == 2);
   assert(backlog_store_pop(bs));
   assert(_page_find(bs, 0)->state == PAGE_RESTORING);
   assert(backlog_store_pop(bs));
   assert(backlog_store_count(bs) == 1);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   _test_head_rows_check(backlog_store_page_get(bs, 0), epp - 1);
   _test_head_tail_check(bs, epp - 2);
   _test_blockers_end(&blockers);
   _test_restores_wait(NULL);
   _test_head_check(bs, epp - 1);
   _test_head_fill(bs, epp - 1, 2);
   assert(backlog_store_count(bs) == 2);
   _test_head_rows_check(backlog_store_page_get(bs, 0), epp);
   _test_head_next_check(backlog_store_page_get(bs, 1), epp, 1);
   backlog_store_free(bs);
   ecore_shutdown();
}

int
tytest_backlog_store_head_restore_sealed(void)
{
   _test_backings_run(_test_head_restore_sealed);
   return 0;
}

/* Whether the store is inside the call that triggered a restore: the
 * prefetch callback asserts it is called from within that call. */
static Eina_Bool _test_inline;

static void
_test_inline_prefetched(void *data, uint32_t page_id)
{
   unsigned int *calls = data;

   assert(_test_inline);
   assert(page_id == 0);
   (*calls)++;
}

/* Test: a restore whose thread cannot start ends within the call that
 * started it - append, newest_get, page_fd_async - expanding the cells on
 * the main loop and calling the prefetch callback and the page_fd_async
 * waiter from within that call. The head comes back RAW and complete, and
 * no restore is left behind. */
static void
_test_head_restore_inline(BacklogStoreBacking backing)
{
   BacklogStore *bs;
   Termcell row[TEST_HEAD_ROW_W];
   const Termcell *newest;
   unsigned int cb_calls = 0;
   uint32_t w, page_id;

   ecore_init();
   bs = _test_restore_store_new(backing);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   backlog_store_prefetch_cb_set(bs, _test_inline_prefetched, &cb_calls);

   /* an append starts the restore, which ends within the append */
   backlog_store_test_fail_next_thread();
   _test_head_row(row, TEST_RESTORE_ENTRIES);
   _test_inline = EINA_TRUE;
   assert(backlog_store_append(bs, row, TEST_HEAD_ROW_W, BACKLOG_STORE_NEW,
                               EINA_TRUE, NULL));
   _test_inline = EINA_FALSE;
   assert(cb_calls == 1);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(!bs->restores && (_restores_alive == 0));
   _test_head_check(bs, TEST_RESTORE_ENTRIES + 1);

   /* newest_get starts it too, and gets the newest entry back at once */
   _test_head_compress(bs);
   backlog_store_test_fail_next_thread();
   _test_inline = EINA_TRUE;
   newest = backlog_store_newest_get(bs, &w, &page_id);
   _test_inline = EINA_FALSE;
   assert(newest && (w == TEST_HEAD_ROW_W) && (page_id == 0));
   _test_head_row(row, TEST_RESTORE_ENTRIES);
   assert(!memcmp(newest, row, sizeof(row)));
   assert(cb_calls == 2);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(!bs->restores && (_restores_alive == 0));

#if defined(__linux__)
   if (backing == BACKLOG_STORE_MEMFD)
     {
        /* a client asking asynchronously is answered within the call,
         * with the head complete: it maps the memfd and reads every row */
        Test_Fd_Async got = { 0, 0, -1 };
        const TermSrvBacklogPage *client;

        _test_head_compress(bs);
        backlog_store_test_fail_next_thread();
        _test_inline = EINA_TRUE;
        assert(backlog_store_page_fd_async(bs, 0, _test_fd_async_done,
                                            &got));
        _test_inline = EINA_FALSE;
        assert((got.calls == 1) && (got.page_id == 0) && (got.fd >= 0));
        assert(cb_calls == 3);
        assert(_page_find(bs, 0)->state == PAGE_RAW);
        assert(!bs->restores && (_restores_alive == 0));
        client = mmap(NULL, bs->geo.page_size, PROT_READ, MAP_SHARED,
                      got.fd, 0);
        assert(client != MAP_FAILED);
        _test_head_rows_check(client, TEST_RESTORE_ENTRIES + 1);
        munmap((void *)client, bs->geo.page_size);
        close(got.fd);
     }
#endif
   backlog_store_free(bs);
   assert(backlog_store_raw_fds_get() == 0);
   ecore_shutdown();
}

int
tytest_backlog_store_head_restore_inline(void)
{
   _test_backings_run(_test_head_restore_inline);
   return 0;
}

/* Holds the next compression worker once it claimed its job: the worker
 * then reads the cells only once the hold is released. A watchdog
 * releases it after a few seconds and sets fired, so that a main loop
 * waiting for that worker fails the test instead of hanging it. */
typedef struct
{
   Eina_Semaphore sem;
   Eina_Thread    watchdog;
   _Atomic int    released;
   _Atomic int    fired;
} Test_Job_Hold;

static void *
_test_job_watchdog(void *data, Eina_Thread t EINA_UNUSED)
{
   Test_Job_Hold *hold = data;
   int i;

   for (i = 0; i < 500 && !atomic_load(&hold->released); i++)
     usleep(10000);
   if (!atomic_load(&hold->released))
     {
        atomic_store(&hold->fired, 1);
        eina_semaphore_release(&hold->sem, 1);
     }
   return NULL;
}

static void
_test_job_hold_start(Test_Job_Hold *hold)
{
   memset(hold, 0, sizeof(*hold));
   assert(eina_semaphore_new(&hold->sem, 0));
   atomic_store(&_test_job_running, 0);
   _test_job_hold = &hold->sem;
   assert(eina_thread_create(&hold->watchdog, EINA_THREAD_NORMAL, -1,
                             _test_job_watchdog, hold));
}

static void
_test_job_hold_wait_running(void)
{
   double until = ecore_time_get() + 10.0;

   while (!atomic_load(&_test_job_running))
     {
        assert(ecore_time_get() < until);
        usleep(100);
     }
}

static void
_test_job_hold_end(Test_Job_Hold *hold)
{
   if (!atomic_load(&hold->fired))
     eina_semaphore_release(&hold->sem, 1);
   atomic_store(&hold->released, 1);
   eina_thread_join(hold->watchdog);
}

static void
_test_job_hold_free(Test_Job_Hold *hold)
{
   _test_job_hold = NULL;
   eina_semaphore_free(&hold->sem);
}

/* A single page store whose head holds TEST_RESTORE_ENTRIES entries of
 * _test_head_fill(), being compressed by a worker held by hold. */
static BacklogStore *
_test_head_compressing_new(BacklogStoreBacking backing, Test_Job_Hold *hold)
{
   BacklogStore *bs = backlog_store_new("test", backing,
                                        TEST_RESTORE_SCROLLBACK);
   double now = ecore_loop_time_get();

   assert(bs);
   _test_head_fill(bs, 0, TEST_RESTORE_ENTRIES);
   _test_job_hold_start(hold);
   backlog_store_maintain(bs, now);
   backlog_store_maintain(bs, now + BACKLOG_QUIET_SECONDS);
   assert(eina_list_count(bs->jobs) == 1);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSING);
   _test_job_hold_wait_running();
   return bs;
}

/* Test: getting the newest entry of a head being compressed, which may be
 * written to, and appending to it, return without waiting for the worker.
 * Either discards the job, whose end leaves the head RAW, its entries
 * intact, and not compressed again before it is quiet. */
static void
_test_head_compressing_append(BacklogStoreBacking backing)
{
   const uint32_t n = TEST_RESTORE_ENTRIES;
   const TermSrvBacklogPage *mapped;
   BacklogStorePage *head;
   Test_Job_Hold hold;
   BacklogStore *bs;
   Termcell *newest;
   uint32_t w, page_id;
   double now;

   ecore_init();
   bs = _test_head_compressing_new(backing, &hold);
   head = _page_find(bs, 0);
   mapped = head->header;
   newest = backlog_store_newest_get(bs, &w, &page_id);
   assert(!atomic_load(&hold.fired));
   assert((w == TEST_HEAD_ROW_W) && (page_id == 0));
   assert(newest ==
          (Termcell *)_test_page_cells(mapped) + (n - 1) * TEST_HEAD_ROW_W);
   assert((head->state == PAGE_COMPRESSING) && !head->tail);
   assert(_test_job_find(bs, 0)->discarded);
   _test_head_tail_check(bs, n - 1);

   _test_head_fill(bs, n, 1);
   assert(!atomic_load(&hold.fired));
   head = _page_find(bs, 0);
   assert((head->state == PAGE_COMPRESSING) && !head->tail);
   assert(head->header == mapped);
   _test_head_tail_check(bs, n);
   _test_head_rows_check(mapped, n + 1);

   _test_job_hold_end(&hold);
   _test_jobs_wait(bs);
   _test_job_hold_free(&hold);
   head = _page_find(bs, 0);
   assert(head->state == PAGE_RAW);
   assert(!head->blob && !head->tail);
   assert((head->attempts == 0) && !head->compress_poor);
   _test_head_check(bs, n + 1);
   assert(_page_find(bs, 0)->header == mapped);

   now = ecore_loop_time_get();
   backlog_store_maintain(bs, now);
   backlog_store_maintain(bs, now + BACKLOG_QUIET_SECONDS - 1.0);
   assert(!bs->jobs);
   backlog_store_maintain(bs, now + BACKLOG_QUIET_SECONDS);
   assert(eina_list_count(bs->jobs) == 1);
   _test_jobs_wait(bs);
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSED);
   _test_head_check(bs, n + 1);
   backlog_store_free(bs);

   /* newest_get alone discards the job too */
   bs = _test_head_compressing_new(backing, &hold);
   assert(backlog_store_newest_get(bs, &w, &page_id));
   assert(!atomic_load(&hold.fired));
   _test_job_hold_end(&hold);
   _test_jobs_wait(bs);
   _test_job_hold_free(&hold);
   head = _page_find(bs, 0);
   assert((head->state == PAGE_RAW) && !head->blob && !head->tail);
   _test_head_check(bs, n);
   backlog_store_free(bs);
   ecore_shutdown();
}

int
tytest_backlog_store_head_compressing_append(void)
{
   _test_backings_run(_test_head_compressing_append);
   return 0;
}

/* Append rows of _test_big_row() from *k on until the head grows. */
static void
_test_head_big_fill_until_grown(BacklogStore *bs, Termcell *big, uint32_t *k)
{
   size_t map_size = _page_find(bs, 0)->map_size;

   do
     {
        _test_big_row(big, *k);
        assert(backlog_store_append(bs, big, TEST_RESTORE_BIG_W,
                                    BACKLOG_STORE_NEW, EINA_TRUE, NULL));
        (*k)++;
     }
   while (_page_find(bs, 0)->map_size == map_size);
   assert(backlog_store_count(bs) == 1);
}

/* Compare page with what _test_head_compressing_grow() appended: the
 * entries of _test_head_fill(), then count of _test_big_row(), the last
 * one extended by ext more. */
static void
_test_head_big_check(const TermSrvBacklogPage *page, uint32_t count,
                     uint32_t ext)
{
   const TermSrvCell *cells = _test_page_cells(page);
   uint32_t j, entry = TEST_RESTORE_ENTRIES + count - 1, off;

   assert(atomic_load(&page->num_entries) == TEST_RESTORE_ENTRIES + count);
   _test_head_entries_check(page, 0, TEST_RESTORE_ENTRIES);
   _test_big_rows_check(page, count - 1);
   off = _test_off(page)[entry];
   assert(off == TEST_RESTORE_ENTRIES * TEST_HEAD_ROW_W +
          (count - 1) * TEST_RESTORE_BIG_W);
   assert(atomic_load(&_test_w(page)[entry]) ==
          (1 + ext) * TEST_RESTORE_BIG_W);
   for (j = 0; j < (1 + ext) * TEST_RESTORE_BIG_W; j++)
     assert(cells[off + j].codepoint ==
            0x100000 + (count - 1) * TEST_RESTORE_BIG_W + j);
}

/* Test: a head that must grow while it is being compressed moves to a new
 * mapping of its cells without waiting for the worker, which keeps
 * reading the old one and unmaps it once it ends. The growth after that
 * leaves the old mapping alone. Clients of a MEMFD store keep following
 * the head in the memfd they got. */
static void
_test_head_compressing_grow(BacklogStoreBacking backing)
{
   const uint32_t n = TEST_RESTORE_ENTRIES;
   const TermSrvBacklogPage *old, *moved, *client = NULL;
   Test_Blockers blockers;
   BacklogStoreJob *job;
   Test_Job_Hold hold;
   BacklogStore *bs;
   Termcell *big;
   size_t old_size, moved_size;
   uint32_t k = 0, ext = 0, memfds;
   int fd;

   ecore_init();
   big = malloc(TEST_RESTORE_BIG_W * sizeof(Termcell));
   assert(big);
   bs = _test_head_compressing_new(backing, &hold);
   job = _test_job_find(bs, 0);
   assert(job);
   old = _page_find(bs, 0)->header;
   old_size = _page_find(bs, 0)->map_size;
   fd = _page_find(bs, 0)->fd;
#if defined(__linux__)
   if (backing == BACKLOG_STORE_MEMFD)
     {
        assert(backlog_store_page_fd(bs, 0) == fd);
        client = mmap(NULL, bs->geo.page_size, PROT_READ, MAP_SHARED, fd, 0);
        assert(client != MAP_FAILED);
     }
#endif
   memfds = _memfds;
   _test_moved_calls = 0;
   backlog_store_moved_cb_set(bs, _test_moved_cb, NULL);

   _test_head_big_fill_until_grown(bs, big, &k);
   assert(!atomic_load(&hold.fired));
   moved = _page_find(bs, 0)->header;
   assert(moved != old);
   moved_size = _page_find(bs, 0)->map_size;
   assert(_page_find(bs, 0)->state == PAGE_COMPRESSING);
   assert(moved_size > old_size);
   assert((job->orphan_map == old) && (job->orphan_size == old_size));
   assert((_test_moved_calls >= 1) && (_test_moved_id == 0));
   assert(_memfds == memfds);
   assert(_page_find(bs, 0)->fd == fd);
   assert(backlog_store_page_get(bs, 0) == moved);
   assert(atomic_load(&moved->num_entries) == n + k);
   _test_head_entries_check(moved, 0, n);
   _test_big_rows_check(moved, k);
   /* the worker still reads it */
   _test_head_entries_check(old, 0, n);
   if (client)
     _test_big_rows_check(client, k);

   /* later growth is the usual one; the newest entry grows, as a page
    * holds too few entries for another growth */
   while (_page_find(bs, 0)->map_size == moved_size)
     {
        _test_big_row(big, k + ext);
        assert(backlog_store_append(bs, big, TEST_RESTORE_BIG_W,
                                    BACKLOG_STORE_EXTEND, EINA_TRUE, NULL));
        ext++;
     }
   assert(!atomic_load(&hold.fired));
   assert(backlog_store_count(bs) == 1);
   assert((job->orphan_map == old) && (job->orphan_size == old_size));
   moved = _page_find(bs, 0)->header;

   _test_job_hold_end(&hold);
   _test_jobs_wait(bs);
   _test_job_hold_free(&hold);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(!_page_find(bs, 0)->blob);
   assert(_page_find(bs, 0)->header == moved);
   assert(_memfds == memfds);
   _test_head_big_check(moved, k, ext);
   if (client)
     {
        _test_head_big_check(client, k, ext);
        munmap((void *)client, bs->geo.page_size);
     }
   backlog_store_free(bs);

   /* without a new mapping, the growth takes the head back from its job,
    * which has not started */
   bs = backlog_store_new("test", backing, TEST_RESTORE_SCROLLBACK);
   assert(bs);
   _test_head_fill(bs, 0, n);
   _test_blockers_start(&blockers);
   backlog_store_maintain(bs, ecore_loop_time_get());
   backlog_store_maintain(bs, ecore_loop_time_get() + BACKLOG_QUIET_SECONDS);
   job = _test_job_find(bs, 0);
   assert(job);
   k = 0;
   backlog_store_test_fail_next_page();
   _test_head_big_fill_until_grown(bs, big, &k);
   assert(!_test_fail_page);
   assert((job->claim == JOB_ABANDONED) && !job->bs && !job->orphan_map);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   assert(!_page_find(bs, 0)->tail);
   _test_head_big_check(_page_find(bs, 0)->header, k, 0);
   _test_blockers_end(&blockers);
   _test_jobs_wait(NULL);
   assert(_page_find(bs, 0)->state == PAGE_RAW);
   _test_head_big_check(_page_find(bs, 0)->header, k, 0);
   backlog_store_free(bs);
   free(big);
   ecore_shutdown();
}

int
tytest_backlog_store_head_compressing_grow(void)
{
   _test_backings_run(_test_head_compressing_grow);
   return 0;
}

/* Test: a store freed while its head is being compressed leaves the
 * mapping the worker reads to the job, whether the head was left alone,
 * appended to, or moved by a growth. */
static void
_test_head_compressing_free(BacklogStoreBacking backing)
{
   unsigned int jobs_alive = _jobs_alive;
   Test_Job_Hold hold;
   BacklogStore *bs;
   Termcell *big;
   uint32_t k = 0;
   int pass;

   ecore_init();
   big = malloc(TEST_RESTORE_BIG_W * sizeof(Termcell));
   assert(big);
   for (pass = 0; pass < 3; pass++)
     {
        bs = _test_head_compressing_new(backing, &hold);
        if (pass >= 1)
          _test_head_fill(bs, TEST_RESTORE_ENTRIES, 1);
        if (pass == 2)
          _test_head_big_fill_until_grown(bs, big, &k);
        assert(!atomic_load(&hold.fired));
        backlog_store_free(bs);
        assert(_jobs_alive == jobs_alive + 1);
        _test_job_hold_end(&hold);
        _test_jobs_wait(NULL);
        _test_job_hold_free(&hold);
        assert(_jobs_alive == jobs_alive);
     }
   assert(backlog_store_raw_fds_get() == 0);
   free(big);
   ecore_shutdown();
}

int
tytest_backlog_store_head_compressing_free(void)
{
   _test_backings_run(_test_head_compressing_free);
   return 0;
}
#endif
