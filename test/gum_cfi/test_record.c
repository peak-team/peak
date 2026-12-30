/* SPDX-License-Identifier: BSD-3-Clause */
#define _GNU_SOURCE
#include <frida-gum.h>
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>

enum { PAGE_COUNT = 3 };
static guint8 *mapping;
static gsize page_size;
static unsigned queries, copy_attempts;
static gsize copy_size;
static gboolean header_is_readable;

static guint8 *mock_header_read(gconstpointer address, gsize requested,
                               gsize *available) {
  ++copy_attempts;
  assert(requested == sizeof(guint32) && copy_size <= requested);
  if (copy_size == requested) {
    guint8 *copy = gum_memory_read(address, requested, available);
    if ((copy != NULL && *available == requested) || !header_is_readable)
      return copy;
    /* Exercise a complete copy even where the kernel denies the syscall.
     * The test marks only known readable header ranges for this fallback. */
    g_free(copy);
  }
  *available = copy_size;
  if (!copy_size)
    return NULL;
  guint8 *copy = g_malloc(copy_size);
  memcpy(copy, address, copy_size);
  return copy;
}

static gboolean count_query_protection(gconstpointer address,
                                       GumPageProtection *protection) {
  ++queries;
  return gum_memory_query_protection(address, protection);
}

static gboolean procfs_unavailable;
static unsigned procfs_stat_attempts;

static int mock_stat(const char *path, struct stat *out) {
  static const char task_prefix[] = "/proc/self/task/";
  if (procfs_unavailable &&
      strncmp(path, task_prefix, sizeof(task_prefix) - 1) == 0) {
    ++procfs_stat_attempts;
    errno = ENOENT;
    return -1;
  }
  return stat(path, out);
}

/* Count real protection queries and control the result of the Gum copy. */
#define gum_memory_read mock_header_read
#define gum_memory_query_protection count_query_protection
#define stat(path, out) mock_stat(path, out)
#include "gum_peak_pc_api.c"
#undef stat
#undef gum_memory_query_protection
#undef gum_memory_read

static void check_procfs_unavailable(void) {
  procfs_stat_attempts = 0;
  procfs_unavailable = TRUE;
  assert(!peak_uw_tid_is_dead((pid_t)syscall(SYS_gettid)));
  assert(procfs_stat_attempts == 2);
  procfs_unavailable = FALSE;
}

static void protect(unsigned page, int protection) {
  assert(mprotect(mapping + page * page_size, page_size, protection) == 0);
}

static void normal(guint8 *p, guint32 length) {
  memcpy(p, &length, sizeof(length));
}

static void extended(guint8 *p, guint64 length) {
  normal(p, UINT32_MAX);
  memcpy(p + 4, &length, sizeof(length));
}

static void check(const guint8 *p, gsize header, gsize length,
                  unsigned expected_queries) {
  PeakCfiCursor cursor = {0};
  guint offset_size = 0;
  queries = copy_attempts = 0;
  assert(peak_cfi_record(p, &cursor, &offset_size, FALSE) == (header != 0));
  assert(copy_attempts == 0 && queries == expected_queries);
  if (header) {
    assert(cursor.ok && cursor.p == p + header && cursor.end == cursor.p + length);
    assert(offset_size == (header == 4 ? 4 : 8));
  } else {
    assert(!cursor.ok && !cursor.p && !cursor.end);
  }
}

static void check_header_copy(void) {
  PeakCfiCursor cursor = {0};
  guint offset_size = 0;
  normal(mapping, 4);
  header_is_readable = TRUE;
  for (copy_size = 0; copy_size <= 4; copy_size += 2) {
    queries = copy_attempts = 0;
    assert(peak_cfi_record(mapping, &cursor, &offset_size, TRUE));
    assert(copy_attempts == 1 && queries == (copy_size != 4));
    assert(cursor.ok && cursor.p == mapping + 4 && cursor.end == mapping + 8);
  }

  copy_size = 4;
  queries = copy_attempts = 0;
  extended(mapping, 8);
  assert(peak_cfi_record(mapping, &cursor, &offset_size, TRUE));
  assert(copy_attempts == 1 && queries == 1 && offset_size == 8);
  assert(cursor.ok && cursor.p == mapping + 12 && cursor.end == mapping + 20);

  guint8 *edge = mapping + page_size;
  protect(1, PROT_READ | PROT_WRITE);
  normal(edge - 4, 4);
  protect(1, PROT_NONE);
  queries = copy_attempts = 0;
  assert(!peak_cfi_record(edge - 4, &cursor, &offset_size, TRUE));
  assert(copy_attempts == 1 && queries == 2);

  queries = copy_attempts = 0;
  assert(!peak_cfi_record((void *)(UINTPTR_MAX - 2), &cursor,
                          &offset_size, TRUE));
  assert(copy_attempts == 0 && queries == 0);

  header_is_readable = FALSE;
  assert(!peak_cfi_record(edge, &cursor, &offset_size, TRUE));
  assert(copy_attempts == 1 && queries == 1);

  protect(1, PROT_READ | PROT_WRITE);
  normal(edge - 2, 4);
  protect(1, PROT_NONE);
  queries = copy_attempts = 0;
  assert(!peak_cfi_record(edge - 2, &cursor, &offset_size, TRUE));
  assert(copy_attempts == 1 && queries == 2);
  copy_size = 0;
}

static void write_fde(guint8 *p, const guint8 *cie_address,
                      guint8 cfa_offset) {
  normal(p, 23);
  guint32 distance = (guint32)((p + 4) - cie_address);
  guint64 location = 0x1000, range = 32;
  memcpy(p + 4, &distance, sizeof(distance));
  memcpy(p + 8, &location, sizeof(location));
  memcpy(p + 16, &range, sizeof(range));
  p[24] = 0x41; /* DW_CFA_advance_loc 1 */
  p[25] = 0x0e; /* DW_CFA_def_cfa_offset */
  p[26] = cfa_offset;
}

static void check_record_reuse(void) {
  protect(1, PROT_READ | PROT_WRITE);
  guint8 *cie = mapping + 8;
  guint8 *fde_a = mapping + 64;
  guint8 *fde_b = mapping + page_size + 64;
  PeakCfiRecords records = {0}, fresh = {0};
  PeakInvokeCfi metadata = {0};
  PeakCfiRow row;
  /* CIE v1, code alignment 1, data alignment -8, RA register 16,
   * initial CFA is rsp + 8. */
  const guint8 cie_body[] = {0, 0, 0, 0, 1, 0, 1, 0x78, 16,
                             0x0c, 7, 8};
  normal(cie, sizeof(cie_body));
  memcpy(cie + 4, cie_body, sizeof(cie_body));
  const guint8 first_fde_cfa = 16, second_fde_cfa = 24;
  write_fde(fde_a, cie, first_fde_cfa);
  write_fde(fde_b, cie, second_fde_cfa);

  queries = 0;
  assert(peak_cfi_snapshot(0x1001, fde_a, &records, &metadata, &row));
  assert(queries == 2 && row.cfa.offset == 8);
  queries = 0;
  assert(peak_cfi_snapshot(0x1002, fde_a, &records, &metadata, &row));
  assert(queries == 0 && records.fde_address == fde_a);
  assert(row.cfa.offset == first_fde_cfa);

  queries = 0;
  assert(peak_cfi_snapshot(0x1002, fde_b, &records, &metadata, &row));
  assert(queries == 2 && records.fde_address == fde_b);
  assert(row.cfa.offset == second_fde_cfa);
  queries = 0;
  assert(peak_cfi_snapshot(0x1001, fde_a, &fresh, &metadata, &row));
  assert(queries == 2);

  protect(0, PROT_NONE);
  queries = 0;
  assert(!peak_cfi_snapshot(0x1002, fde_b, &fresh, &metadata, &row));
  assert(queries == 2 && fresh.fde_address == NULL);
  protect(0, PROT_READ | PROT_WRITE);
  queries = 0;
  assert(peak_cfi_snapshot(0x1002, fde_b, &fresh, &metadata, &row));
  assert(queries == 2);
}

/* A child inherits the caller's TLS and executable return frames. Creating a
 * sampled worker must not reclaim the still-live caller under its old TID. */
static void *fork_reap_worker(void *unused) {
  (void)unused;
  assert(peak_uw_owner_ensure());
  return NULL;
}

static void check_inherited_owner(PeakUwThread *owner, PeakUwBlock *block) {
  pthread_t worker;
  assert(pthread_create(&worker, NULL, fork_reap_worker, NULL) == 0);
  assert(pthread_join(worker, NULL) == 0);
  (void)peak_uw_reap_dead_threads();
  gboolean mapped = FALSE;
  for (PeakUwThread *candidate = peak_uw_owners; candidate;
       candidate = candidate->next)
    if (candidate == owner)
      mapped = TRUE;
  assert(mapped);
  assert(peak_uw_thread == owner);
  assert(owner->tid == (pid_t)syscall(SYS_gettid));
  assert(owner->blocks == block);
  assert(owner->free != NULL);
}

static void check_fork_owner(void) {
  assert(peak_uw_owner_ensure());
  assert(peak_uw_grow());
  PeakUwThread *owner = peak_uw_thread;
  PeakUwBlock *block = owner->blocks;
  pid_t original_tid = owner->tid;
  pid_t child = fork();
  assert(child >= 0);
  if (child == 0) {
    check_inherited_owner(owner, block);
    pid_t grandchild = fork();
    assert(grandchild >= 0);
    if (grandchild == 0) {
      check_inherited_owner(owner, block);
      _exit(0);
    }
    int status = 0;
    assert(waitpid(grandchild, &status, 0) == grandchild);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    _exit(0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  assert(owner->tid == original_tid && owner->blocks == block);
  /* This test has installed no target hooks and owns the sole frame pool. */
  assert(peak_uw_owners == owner && owner->next == NULL);
  assert(pthread_setspecific(peak_uw_key, NULL) == 0);
  peak_uw_thread = NULL;
  peak_uw_owners = NULL;
  peak_uw_owner_free(owner);
}

int main(void) {
  assert(gum_interceptor_peak_unwind_lifecycle_init());
  gum_init_embedded();
  page_size = gum_query_page_size();
  assert(page_size >= 64 + 27 && page_size <= UINT32_MAX / PAGE_COUNT);
  mapping = mmap(NULL, PAGE_COUNT * page_size, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mapping != MAP_FAILED);
  for (unsigned i = 0; i < PAGE_COUNT; ++i)
    protect(i, PROT_READ | PROT_WRITE);

  guint8 *edge = mapping + page_size;
  normal(mapping, 4);
  check(mapping, 4, 4, 1);
  extended(mapping, 8);
  check(mapping, 12, 8, 2);

  normal(edge - 8, 4);
  check(edge - 8, 4, 4, 1);
  extended(edge - 20, 8);
  check(edge - 20, 12, 8, 2);

  normal(edge - 8, 5);
  check(edge - 8, 4, 5, 3);
  normal(edge - 2, 4);
  check(edge - 2, 4, 4, 4);
  extended(edge - 20, 9);
  check(edge - 20, 12, 9, 4);
  extended(edge - 6, 8);
  check(edge - 6, 12, 8, 5);

  normal(mapping, 2 * page_size);
  check(mapping, 4, 2 * page_size, 4);
  protect(2, PROT_NONE);
  check(mapping, 0, 0, 4);

  normal(edge - 8, 5);
  protect(1, PROT_NONE);
  check(edge - 8, 0, 0, 3);
  protect(1, PROT_READ | PROT_WRITE);
  normal(edge - 2, 4);
  protect(1, PROT_NONE);
  check(edge - 2, 0, 0, 2);
  protect(1, PROT_READ | PROT_WRITE);
  extended(edge - 6, 8);
  protect(1, PROT_NONE);
  check(edge - 6, 0, 0, 3);
  extended(edge - 20, 8);
  check(edge - 20, 12, 8, 2);

  normal(mapping, 3);
  check(mapping, 0, 0, 1);
  extended(mapping, 7);
  check(mapping, 0, 0, 2);
  extended(mapping, UINT64_MAX);
  check(mapping, 0, 0, 2); /* Header size plus length wraps. */
  extended(mapping, UINTPTR_MAX - (guintptr)mapping - 11);
  check(mapping, 0, 0, 2); /* Record end address wraps. */
  check((void *)(UINTPTR_MAX - 2), 0, 0, 0); /* Header address wraps. */

  check_record_reuse();
  check_header_copy();

  normal(mapping, 4);
  check(mapping, 4, 4, 1);
  protect(0, PROT_NONE);
  check(mapping, 0, 0, 1); /* Recheck at the same address. */

  assert(munmap(mapping, PAGE_COUNT * page_size) == 0);
  check_procfs_unavailable();
  check_fork_owner();
  gum_deinit_embedded();
  return 0;
}
