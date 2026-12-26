/**
 * @file provsql_mmap.c
 * @brief Background worker registration and IPC primitives for mmap-backed storage.
 *
 * Implements the PostgreSQL background worker lifecycle functions declared
 * in @c provsql_mmap.h:
 * - @c RegisterProvSQLMMapWorker(): registers the worker with the postmaster
 *   during @c _PG_init().
 * - @c provsql_mmap_worker(): worker entry point; sets up signal handlers
 *   and enters @c provsql_mmap_main_loop().
 *
 * The IPC between normal backends and the background worker is handled in
 * @c MMappedCircuit.cpp.  This file provides the PostgreSQL-specific glue
 * (background worker API, signal handling).
 *
 * Also declares the shared write buffer @c buffer[] and position counter
 * @c bufferpos used by the @c STARTWRITEM / @c ADDWRITEM / @c SENDWRITEM
 * macros in @c provsql_mmap.h.
 *
 * The gate-creation SQL functions (e.g. @c create_gate()) that backends
 * call are also implemented here; they acquire the IPC lock, write a
 * message to the background worker, and wait for an acknowledgment.
 */
#include "provsql_mmap.h"
#include "provsql_rmgr.h"
#include "provsql_shmem.h"
#include "provsql_utils.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <poll.h>
#include <math.h>
#include <assert.h>

#include "postgres.h"
#include "access/xact.h"
#include "postmaster/bgworker.h"
#include "storage/fd.h"
#include "fmgr.h"
#include "funcapi.h"
#include "utils/array.h"
#include "access/htup_details.h"
#include "utils/builtins.h"

#include "circuit_cache.h"

#ifdef PROVSQL_INPROCESS_STORE

char *buffer = NULL; // flawfinder: ignore
unsigned bufferpos = 0;
size_t buffercap = 0;

void provsql_buffer_ensure(size_t need)
{
  if(need > buffercap) {
    size_t newcap = buffercap ? buffercap * 2 : 4096;
    while(newcap < need)
      newcap *= 2;
    buffer = realloc(buffer, newcap);
    if(!buffer)
      provsql_error("ProvSQL: out of memory growing the IPC buffer");
    buffercap = newcap;
  }
}

bool provsql_store_cancel_requested(void)
{
  return QueryCancelPending || ProcDiePending;
}

/* No background worker in the single-process build. */

#else

char buffer[PIPE_BUF]={}; // flawfinder: ignore
unsigned bufferpos=0;

/* The worker's read buffer.  A message is a dozen fields, and a read() per
   field made the worker slower than the backends that feed it: they then
   wait on the full pipe.  The pipe holds 64 KiB, which is what one read()
   can bring back. */
#define WORKER_READ_BUFFER (64 * 1024)
static char worker_buffer[WORKER_READ_BUFFER]; // flawfinder: ignore
static size_t worker_buffer_pos = 0, worker_buffer_len = 0;

/* Store messages WAL replay could not hand to the worker, which was not
   running yet: read from the spool file when the worker starts, and served
   before anything from the pipe (see provsql_replay_store_message). */
static char *spool_data = NULL;
static size_t spool_pos = 0, spool_len = 0;
bool provsql_worker_from_spool = false;

bool provsql_worker_spooled(void)
{
  return spool_pos < spool_len;
}

bool provsql_worker_buffered(void)
{
  return provsql_worker_spooled() || worker_buffer_pos < worker_buffer_len;
}

/* Take the spool file into memory and remove it; called by the worker under
   the store lock, before it announces itself ready. */
static void provsql_take_replay_spool(void)
{
  int fd = open(PROVSQL_REPLAY_SPOOL, O_RDONLY | PG_BINARY, 0);
  struct stat st;

  if(fd < 0)
    return;
  if(fstat(fd, &st) == 0 && st.st_size > 0) {
    spool_data = malloc((size_t) st.st_size);
    if(spool_data == NULL || !provsql_read_all(fd, spool_data, (size_t) st.st_size)) {
      close(fd);
      provsql_error("Cannot read the replay spool %s", PROVSQL_REPLAY_SPOOL);
    }
    spool_len = (size_t) st.st_size;
    spool_pos = 0;
    provsql_log("replaying %zu bytes of store messages spooled during "
                "crash recovery", spool_len);
  }
  close(fd);
}

bool provsql_worker_read(void *dst, size_t n)
{
  char *p = dst;

  while(n > 0 && spool_pos < spool_len) {
    size_t take = spool_len - spool_pos < n ? spool_len - spool_pos : n;
    memcpy(p, spool_data + spool_pos, take);
    spool_pos += take;
    p += take;
    n -= take;
    if(spool_pos == spool_len) {
      /* Applied in full (a message is never split between the spool and
         the pipe): the file can go.  Should the worker die before, its
         next start applies the spool again, which the store's writes
         allow (a gate, an annotation or a probability written twice with
         the same value). */
      free(spool_data);
      spool_data = NULL;
      spool_pos = spool_len = 0;
      unlink(PROVSQL_REPLAY_SPOOL);
    }
  }

  while(n > 0) {
    size_t avail = worker_buffer_len - worker_buffer_pos;
    if(avail > 0) {
      size_t take = avail < n ? avail : n;
      memcpy(p, worker_buffer + worker_buffer_pos, take);
      worker_buffer_pos += take;
      p += take;
      n -= take;
      continue;
    }
    {
      ssize_t r = read(provsql_shared_state->pipebmr, worker_buffer, // flawfinder: ignore
                       WORKER_READ_BUFFER);
      if(r < 0 && errno == EINTR)
        continue;
      if(r <= 0)
        return false;
      worker_buffer_pos = 0;
      worker_buffer_len = (size_t) r;
    }
  }
  return true;
}

bool provsql_read_all(int fd, void *dst, size_t n)
{
  /* A read interrupted by a signal must be tried again: given up, it
   * leaves the rest of the message in the pipe, for the next reader. */
  char *p = dst;
  size_t remaining = n;
  while(remaining > 0) {
    ssize_t r = read(fd, p, remaining); // flawfinder: ignore
    if(r < 0 && errno == EINTR)
      continue;
    if(r <= 0)
      return false;
    remaining -= r;
    p += r;
  }
  return true;
}

bool provsql_write_all(int fd, const void *src, size_t n)
{
  /* A write to a pipe interrupted by a signal returns what it wrote so
   * far: the rest must be written too, or the reader waits for it forever. */
  const char *p = src;
  size_t remaining = n;
  while(remaining > 0) {
    ssize_t r = write(fd, p, remaining);
    if(r < 0) {
      if(errno == EINTR)
        continue;
      return false;
    }
    remaining -= r;
    p += r;
  }
  return true;
}

void provsql_request_start(void)
{
  pg_atomic_write_u32(&provsql_shared_state->cancel_request, 0);
}

bool provsql_wait_reply(void)
{
  struct pollfd pfd;
  bool cancelled = false;

  pfd.fd = provsql_shared_state->pipembr;
  pfd.events = POLLIN;
  for(;;) {
    int r;
    if(!cancelled && (QueryCancelPending || ProcDiePending)) {
      cancelled = true;
      pg_atomic_write_u32(&provsql_shared_state->cancel_request, 1);
    }
    /* A signal may not interrupt poll(): looked at again every 100 ms */
    r = poll(&pfd, 1, cancelled ? -1 : 100);
    /* Readable, or an error the read reports */
    if(r > 0 || (r < 0 && errno != EINTR))
      return cancelled;
  }
}

bool provsql_store_cancel_requested(void)
{
  return pg_atomic_read_u32(&provsql_shared_state->cancel_request) != 0;
}

#if PG_VERSION_NUM >= 190000
/* PostgreSQL 19 changed the default background-worker SIGTERM handler
 * from bgworker_die() (immediate FATAL from the signal handler) to the
 * flag-based die(), which only acts at the next CHECK_FOR_INTERRUPTS().
 * This worker blocks in read() on the IPC pipe (restarted by
 * SA_RESTART), so it would never observe the flag and a fast shutdown
 * would hang on it.  Restore the pre-19 semantics: the worker holds no
 * transaction state, and being interrupted between messages leaves the
 * store consistent, so exiting mid-read is fine.  (Being interrupted
 * *during* a write is what the write ordering in MMappedCircuit.cpp is
 * there for; provsql.check_store() reports what an interruption left
 * behind.) */
static void provsql_worker_die(SIGNAL_ARGS)
{
  ereport(FATAL,
          (errcode(ERRCODE_ADMIN_SHUTDOWN),
           errmsg("terminating background worker \"%s\" due to administrator command",
                  MyBgworkerEntry->bgw_type)));
}
#endif

PGDLLEXPORT void provsql_mmap_worker(Datum ignored)
{
#if PG_VERSION_NUM >= 190000
  pqsignal(SIGTERM, provsql_worker_die);
#endif
  BackgroundWorkerUnblockSignals();
  initialize_provsql_mmap();
  close(provsql_shared_state->pipebmw);
  close(provsql_shared_state->pipembr);
  /* From here on, WAL replay writes to the pipe; what it wrote before is in
     the spool, which is applied first. */
  provsql_shmem_lock_exclusive_wait();
  provsql_take_replay_spool();
  provsql_shared_state->worker_ready = true;
  provsql_shmem_unlock();
  provsql_log("%s initialized", MyBgworkerEntry->bgw_name);

  provsql_mmap_main_loop();

  destroy_provsql_mmap();
}

void RegisterProvSQLMMapWorker(void)
{
  BackgroundWorker worker;

  snprintf(worker.bgw_name, BGW_MAXLEN, "ProvSQL MMap Worker");
  snprintf(worker.bgw_type, BGW_MAXLEN, "ProvSQL MMap");

  worker.bgw_flags = BGWORKER_SHMEM_ACCESS;
  worker.bgw_start_time = BgWorkerStart_PostmasterStart;
  worker.bgw_restart_time = 1;

  snprintf(worker.bgw_library_name, BGW_MAXLEN, "provsql");
  snprintf(worker.bgw_function_name, BGW_MAXLEN, "provsql_mmap_worker");
  worker.bgw_main_arg = (Datum) 0;
  worker.bgw_notify_pid = 0;

  RegisterBackgroundWorker(&worker);
}

#endif /* PROVSQL_INPROCESS_STORE */

/* -------------------------------------------------------------------------
 * Durability of the store across a machine crash
 *
 * A backend's writes reach the worker over a FIFO pipe and the worker
 * applies them to the mmap files, but nothing forces those files to disk
 * at the moment the writing transaction commits: the heap's WAL record is
 * fsynced, the circuit's bytes are not.  After a crash of the machine
 * (PostgreSQL crashing is harmless -- the page cache outlives it) a
 * committed row can reference a gate that never reached the disk, and an
 * unknown token reads back as an input gate, so the loss is silent.
 *
 * Two things narrow that window.  The worker forces the files out shortly
 * after the last write (PROVSQL_STORE_FLUSH_INTERVAL_MS), which bounds the
 * loss.  And, when provsql.store_synchronous_commit is on, a transaction that
 * wrote to the store sends a sync request before it commits and waits for
 * the reply, which closes the window entirely: the reply comes after every
 * earlier message of this backend has been applied and forced.
 * ------------------------------------------------------------------------- */

bool provsql_store_synchronous_commit = false;

/** Whether the current transaction has written anything to the store. */
static bool store_written = false;
static bool store_callbacks_registered = false;

/** @brief Send the sync barrier and wait for the worker's acknowledgement. */
static void provsql_store_sync_barrier(void)
{
  char ack;

  STARTWRITEM();
  ADDWRITEM("S", char);
  ADDWRITEDB();

  provsql_shmem_lock_exclusive();
  if(!SENDWRITEM() || !READB(ack, char)) {
    provsql_shmem_unlock();
    provsql_error("Cannot communicate with pipe (message type S)");
  }
  provsql_shmem_unlock();
}

void provsql_store_close(Oid db_oid)
{
  Oid db_tablespace = InvalidOid;
  char ack;

#ifndef PROVSQL_INPROCESS_STORE
  /* A single-user backend has no worker to ask, and a worker that is not
     ready has nothing open. */
  if(!IsUnderPostmaster || !provsql_shared_state->worker_ready)
    return;
#endif

  STARTWRITEM();
  ADDWRITEM("D", char);
  ADDWRITEM(&db_oid, Oid);
  ADDWRITEM(&db_tablespace, Oid);

  provsql_shmem_lock_exclusive();
  if(!SENDWRITEM() || !READB(ack, char)) {
    provsql_shmem_unlock();
    provsql_error("Cannot communicate with pipe (message type D)");
  }
  provsql_shmem_unlock();
}

static void provsql_store_xact_callback(XactEvent event, void *arg)
{
  (void) arg;
  switch(event) {
  case XACT_EVENT_PRE_COMMIT:
  case XACT_EVENT_PRE_PREPARE:
    /* Still inside the transaction, so raising here aborts the commit
       rather than leaving it half-durable. */
    if(store_written && provsql_store_synchronous_commit)
      provsql_store_sync_barrier();
    break;
  case XACT_EVENT_COMMIT:
  case XACT_EVENT_ABORT:
  case XACT_EVENT_PREPARE:
  case XACT_EVENT_PARALLEL_COMMIT:
  case XACT_EVENT_PARALLEL_ABORT:
    store_written = false;
    break;
  default:
    break;
  }
}

/** @brief What every store mutation does before it reaches the pipe:
 *  refuse it on a standby, and write it to the WAL.  @p data is the
 *  complete message, opcode first. */
static void provsql_log_store_write(const char *data, size_t len)
{
  if(!provsql_store_write_allowed())
    ereport(ERROR,
            (errcode(ERRCODE_READ_ONLY_SQL_TRANSACTION),
             errmsg("cannot write to the ProvSQL circuit store during recovery"),
             errdetail("The store is maintained on a standby by replaying the "
                       "primary's records; a backend writing to it would make "
                       "the two diverge."),
             errhint("Provenance queries create gates as they run, reads "
                     "included, so they only work on the primary.")));
  provsql_wal_log_store_message(data, len);
}

/** @brief The same, for a mutation made by a live transaction: it also
 *  arms the at-commit sync barrier. */
static void provsql_before_store_write(const char *data, size_t len)
{
  provsql_log_store_write(data, len);
  provsql_store_note_write();
}

void provsql_store_note_write(void)
{
  if(!store_callbacks_registered) {
    RegisterXactCallback(provsql_store_xact_callback, NULL);
    store_callbacks_registered = true;
  }
  store_written = true;
}

bool provsql_store_written(void)
{
  return store_written;
}

void provsql_circuit_cleanup_request(bool dry_run, const pg_uuid_t *roots,
                                     int64 nb_roots,
                                     provsql_cleanup_result *out)
{
  char flag = dry_run ? 1 : 0;
  unsigned long n = (unsigned long) nb_roots;

  /* The root set is as large as the number of distinct tokens stored in
     the database, so it does not fit one atomic pipe write.  The lock is
     held across the whole exchange, which is what makes the sequence of
     writes one message; nothing else can be talking to the worker anyway,
     since the caller holds the database exclusively. */
  provsql_shmem_lock_exclusive();

  STARTWRITEM();
  ADDWRITEM("X", char);
  ADDWRITEDB();
  ADDWRITEM(&flag, char);
  ADDWRITEM(&n, unsigned long);
  if(!SENDWRITEM()) {
    provsql_shmem_unlock();
    provsql_error("Cannot write to pipe (message type X)");
  }

#ifdef PROVSQL_INPROCESS_STORE
  /* The in-memory FIFO has no atomicity limit and the dispatch runs
     inside SENDWRITEM, so the roots must accompany the header. */
  provsql_shmem_unlock();
  provsql_error("circuit_cleanup is not available in the single-process build");
#else
  {
    unsigned long per_batch = PIPE_BUF / sizeof(pg_uuid_t);
    for(unsigned long i = 0; i < n; ) {
      unsigned long j;
      STARTWRITEM();
      for(j = 0; j < per_batch && i < n; ++j, ++i)
        ADDWRITEM(&roots[i], pg_uuid_t);
      if(!SENDWRITEM()) {
        provsql_shmem_unlock();
        provsql_error("Cannot write to pipe (message type X)");
      }
    }
  }

  if(!READB(out->gates_before, uint64) || !READB(out->gates_after, uint64)
     || !READB(out->wires_before, uint64) || !READB(out->wires_after, uint64)
     || !READB(out->extra_before, uint64) || !READB(out->extra_after, uint64)) {
    provsql_shmem_unlock();
    provsql_error("Cannot read response from pipe (message type X)");
  }
  provsql_shmem_unlock();
#endif
}

#ifndef PROVSQL_INPROCESS_STORE
/* The replay spool, open in the startup process while it writes to it */
static int replay_spool_fd = -1;
#endif

void provsql_replay_spool_close(void)
{
#ifndef PROVSQL_INPROCESS_STORE
  /* Synced before the end-of-recovery checkpoint, after which the WAL it
     comes from is not replayed again: the spool is all that is left of it
     until the worker applies it. */
  if(replay_spool_fd >= 0) {
    if(pg_fsync(replay_spool_fd) != 0)
      provsql_error("Cannot sync the replay spool %s", PROVSQL_REPLAY_SPOOL);
    close(replay_spool_fd);
    replay_spool_fd = -1;
  }
#endif
}

void provsql_replay_store_message(const char *data, size_t len)
{
#ifdef PROVSQL_INPROCESS_STORE
  (void) data; (void) len;
#else
  const char *p = data;
  size_t left = len;

  if(len == 0)
    return;

  /* The worker is the single writer, in recovery as in normal running:
     the message goes back down the same pipe a backend would use.  The
     lock is held across the whole write so the (possibly chunked)
     message stays one message. */
  provsql_shmem_lock_exclusive_wait();

  /* After a crash, PostgreSQL starts the background workers only once
     recovery is over: nothing reads the pipe, which fills, and a message
     that is answered waits for ever, so recovery never ends.  Until the
     worker announces itself, the message goes to a spool file the worker
     applies first when it starts. */
  if(!provsql_shared_state->worker_ready) {
    if(replay_spool_fd < 0) {
      replay_spool_fd = open(PROVSQL_REPLAY_SPOOL,
                             O_WRONLY | O_CREAT | O_APPEND | PG_BINARY,
                             S_IRUSR | S_IWUSR);
      if(replay_spool_fd < 0) {
        provsql_shmem_unlock();
        provsql_error("Cannot open the replay spool %s", PROVSQL_REPLAY_SPOOL);
      }
    }
    while(left > 0) {
      ssize_t w = write(replay_spool_fd, p, left);
      if(w <= 0) {
        provsql_shmem_unlock();
        provsql_error("Cannot write to the replay spool %s",
                      PROVSQL_REPLAY_SPOOL);
      }
      p += w;
      left -= (size_t) w;
    }
    provsql_shmem_unlock();
    return;
  }

  while(left > 0) {
    size_t chunk = left > PIPE_BUF ? PIPE_BUF : left;
    if(!provsql_write_all(provsql_shared_state->pipebmw, p, chunk)) {
      provsql_shmem_unlock();
      provsql_error("Cannot replay a store message to the pipe");
    }
    p += chunk;
    left -= chunk;
  }

  /* Opcodes that answer must be drained, or the reply would be read as
     the answer to somebody else's later question. */
  if(data[0] == 'P') {
    char result;
    double stored;
    if(!READB(result, char) || !READB(stored, double)) {
      provsql_shmem_unlock();
      provsql_error("Cannot read the reply to a replayed store message");
    }
  }

  provsql_shmem_unlock();
#endif
}

PG_FUNCTION_INFO_V1(check_store);
/**
 * @brief Report what does not add up in this database's circuit store.
 *
 * A store nothing has damaged answers zero to every count.  A non-zero
 * one means a write was interrupted at a point the ordering rules do not
 * cover, or that a set of files was copied at different instants -- a
 * file-level backup of a running server, or a base backup.
 * @c provsql.circuit_cleanup() rebuilds the store from what is still
 * reachable.
 */
Datum check_store(PG_FUNCTION_ARGS)
{
  char unclean;
  unsigned long nb_gates, nb_mapping, next_value,
                dangling, unreferenced, bad_wires, bad_extra;
  TupleDesc tupdesc;
  Datum values[8];
  bool nulls[8] = {false, false, false, false, false, false, false, false};

  STARTWRITEM();
  ADDWRITEM("k", char);
  ADDWRITEDB();

  provsql_shmem_lock_exclusive();
  if(!SENDWRITEM()
     || !READB(unclean, char)
     || !READB(nb_gates, unsigned long)
     || !READB(nb_mapping, unsigned long)
     || !READB(next_value, unsigned long)
     || !READB(dangling, unsigned long)
     || !READB(unreferenced, unsigned long)
     || !READB(bad_wires, unsigned long)
     || !READB(bad_extra, unsigned long)) {
    provsql_shmem_unlock();
    provsql_error("Cannot communicate with pipe (message type k)");
  }
  provsql_shmem_unlock();

  if(get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
    provsql_error("check_store: expected composite return type");
  tupdesc = BlessTupleDesc(tupdesc);

  values[0] = BoolGetDatum(unclean != 0);
  values[1] = Int64GetDatum((int64) nb_gates);
  values[2] = Int64GetDatum((int64) nb_mapping);
  values[3] = Int64GetDatum((int64) next_value);
  values[4] = Int64GetDatum((int64) dangling);
  values[5] = Int64GetDatum((int64) unreferenced);
  values[6] = Int64GetDatum((int64) bad_wires);
  values[7] = Int64GetDatum((int64) bad_extra);

  PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

PG_FUNCTION_INFO_V1(get_gate_type);
/** @brief PostgreSQL-callable wrapper for get_gate_type().
 *
 * On cache miss this fetches BOTH the gate type and its children from
 * the worker, in one critical section, then caches them together. If
 * we cached only the type (with an empty children list), a subsequent
 * get_children() call for the same token would consult the cache, find
 * the entry, and return 0 children : never querying the worker for the
 * real children. provsql.provenance_evaluate hits exactly that pattern
 * (it calls get_gate_type first, then unnest(get_children(...))) and
 * silently folds plus/times gates over an empty set.
 */
/** @brief Fetch a gate's type and children, cache-first with a worker
 *  round-trip (and cache fill) on a miss.  Factored out of the
 *  get_gate_type() wrapper for in-extension callers that walk the circuit
 *  from C (e.g. the annotation-transparent set_prob()).  On return
 *  @p *children_out is a @c calloc'd array to be freed by the caller, or
 *  @c NULL when the gate has no children. */
gate_type provsql_fetch_gate(const pg_uuid_t *token,
                             unsigned *nb_children_out,
                             pg_uuid_t **children_out)
{
  gate_type type;
  unsigned nb_children = 0;
  pg_uuid_t *children = NULL;

  type = circuit_cache_get_type(*token);
  if(type!=gate_invalid) {
    *nb_children_out = circuit_cache_get_children(*token, children_out);
    return type;
  }

  /* Type fetch (message 't'). */
  STARTWRITEM();
  ADDWRITEM("t", char);
  ADDWRITEDB();
  ADDWRITEM(token, pg_uuid_t);

  provsql_shmem_lock_exclusive();

  if(!SENDWRITEM() || !READB(type, gate_type)) {
    provsql_shmem_unlock();
    provsql_error("Cannot communicate on pipe (message type t)");
  }

  /* Children fetch (message 'c'), batched in the same critical
   * section so the cache entry below is complete. Skipped when the
   * token is unknown (worker reports gate_invalid). */
  if(type != gate_invalid) {
    STARTWRITEM();
    ADDWRITEM("c", char);
    ADDWRITEDB();
    ADDWRITEM(token, pg_uuid_t);

    if(!SENDWRITEM() || !READB(nb_children, unsigned)) {
      provsql_shmem_unlock();
      provsql_error("Cannot communicate on pipe (message type c during get_gate_type)");
    }

    if(nb_children > 0) {
      children = calloc(nb_children, sizeof(pg_uuid_t));
      if(!READB_BYTES(children, nb_children * sizeof(pg_uuid_t))) {
        provsql_shmem_unlock();
        provsql_error("Cannot read children from pipe (during get_gate_type)");
      }
    }
  }

  provsql_shmem_unlock();

  /* Skip caching the gate_input lazy default: MMappedCircuit::getGateType
   * returns gate_input both for real input gates and for tokens that are
   * not yet in the mapping. Caching the latter would poison subsequent
   * create_gate() calls in this session (the cache hit would short-circuit
   * the worker IPC, dropping the gate). The cost is one extra IPC per
   * lookup of a real input gate -- acceptable. */
  if(!(type == gate_input && nb_children == 0))
    circuit_cache_create_gate(*token, type, nb_children, children);
  *nb_children_out = nb_children;
  *children_out = children;
  return type;
}

Datum get_gate_type(PG_FUNCTION_ARGS)
{
  pg_uuid_t *token = DatumGetUUIDP(PG_GETARG_DATUM(0));
  gate_type type;
  constants_t constants=get_constants(true);
  unsigned nb_children = 0;
  pg_uuid_t *children = NULL;

  if(PG_ARGISNULL(0))
    PG_RETURN_NULL();

  type = provsql_fetch_gate(token, &nb_children, &children);
  if(children) free(children);
  PG_RETURN_INT32(constants.GATE_TYPE_TO_OID[type]);
}

/** @brief Internal entry point behind create_gate(): cache + worker IPC.
 *
 * Factored out of the SQL-callable wrapper so in-extension C/C++ code
 * (e.g. the decomposition-aligned reachability materialiser) can create
 * gates without Datum marshalling or gate-type-OID lookups.  Same
 * semantics: write-through to the per-session cache, then the C message
 * to the background worker; MMappedCircuit::createGate is idempotent on
 * already-mapped tokens. */
void provsql_internal_create_gate(const pg_uuid_t *token, gate_type type,
                                  unsigned nb_children,
                                  const pg_uuid_t *children_data)
{
  /* Populate the per-session cache, but unconditionally fall through to
   * the worker IPC: a cache hit only proves "this token has been seen
   * in this session before" (e.g. by get_gate_type returning the
   * gate_input lazy default for an unknown token) -- not "the worker
   * already has a gate for it". Skipping the IPC on a cache hit caused
   * silently-dropped create_gate calls under concurrent backends.
   * MMappedCircuit::createGate is idempotent on already-mapped tokens. */
  circuit_cache_create_gate(*token, type, nb_children, children_data);

  /* The WAL record is the whole logical message, children included, even
     though the pipe may need several writes for it. */
  {
    size_t header = sizeof(char) + 2 * sizeof(Oid) + sizeof(pg_uuid_t)
                    + sizeof(gate_type) + sizeof(unsigned);
    size_t len = header + nb_children * sizeof(pg_uuid_t);
    char *msg = palloc(len);
    char *p = msg;
    *p++ = 'C';
    memcpy(p, &MyDatabaseId, sizeof(Oid)); p += sizeof(Oid);
    memcpy(p, &MyDatabaseTableSpace, sizeof(Oid)); p += sizeof(Oid);
    memcpy(p, token, sizeof(pg_uuid_t)); p += sizeof(pg_uuid_t);
    memcpy(p, &type, sizeof(gate_type)); p += sizeof(gate_type);
    memcpy(p, &nb_children, sizeof(unsigned)); p += sizeof(unsigned);
    for(unsigned i=0; i<nb_children; ++i) {
      memcpy(p, &children_data[i], sizeof(pg_uuid_t));
      p += sizeof(pg_uuid_t);
    }
    provsql_before_store_write(msg, len);
    pfree(msg);
  }

  STARTWRITEM();
  ADDWRITEM("C", char);
  ADDWRITEDB();
  ADDWRITEM(token, pg_uuid_t);
  ADDWRITEM(&type, gate_type);
  ADDWRITEM(&nb_children, unsigned);

#ifdef PROVSQL_INPROCESS_STORE
  /* The in-memory FIFO has no PIPE_BUF atomicity limit: always send the
     gate and all its children as a single message. */
  if(1) {
#else
  if(PIPE_BUF-bufferpos>nb_children*sizeof(pg_uuid_t)) {
#endif
    // Enough space in the buffer for an atomic write, no need of
    // exclusive locks

    for(unsigned i=0; i<nb_children; ++i)
      ADDWRITEM(&children_data[i], pg_uuid_t);

    provsql_shmem_lock_shared();
    if(!SENDWRITEM()) {
      provsql_shmem_unlock();
      provsql_error("Cannot write to pipe (message type C)");
    }
    provsql_shmem_unlock();
  }
#ifndef PROVSQL_INPROCESS_STORE
  else {
    // Not enough space in buffer, pipe write won't be atomic, we need to
    // make several writes and use locks
    unsigned children_per_batch = PIPE_BUF/sizeof(pg_uuid_t);

    provsql_shmem_lock_exclusive();

    if(!SENDWRITEM()) {
      provsql_shmem_unlock();
      provsql_error("Cannot write to pipe (message type C)");
    }

    for(unsigned j=0; j<1+(nb_children-1)/children_per_batch; ++j) {
      STARTWRITEM();

      for(unsigned i=j*children_per_batch; i<(j+1)*children_per_batch && i<nb_children; ++i) {
        ADDWRITEM(&children_data[i], pg_uuid_t);
      }

      if(!SENDWRITEM()) {
        provsql_shmem_unlock();
        provsql_error("Cannot write to pipe (message type C)");
      }
    }

    provsql_shmem_unlock();
  }
#endif
}

/** @brief Send a probability write and read back what the store made of
 *  it.  @p tracked arms the at-commit sync barrier; the one caller that
 *  passes false is the rollback path, which runs when the transaction
 *  that would have committed is already gone. */
static provsql_set_prob_result provsql_send_set_prob(const pg_uuid_t *token,
                                                     double prob,
                                                     double *existing,
                                                     bool tracked)
{
  char result;
  double stored;

  STARTWRITEM();
  ADDWRITEM("P", char);
  ADDWRITEDB();
  ADDWRITEM(token, pg_uuid_t);
  ADDWRITEM(&prob, double);
  if(tracked)
    provsql_before_store_write(buffer, bufferpos);
  else
    provsql_log_store_write(buffer, bufferpos);

  provsql_shmem_lock_exclusive();
  if(!SENDWRITEM() || !READB(result, char) || !READB(stored, double)) {
    provsql_shmem_unlock();
    provsql_error("Cannot communicate with pipe (message type P)");
  }
  provsql_shmem_unlock();

  if(existing)
    *existing = stored;
  return (provsql_set_prob_result) result;
}

provsql_set_prob_result provsql_internal_set_prob(const pg_uuid_t *token,
                                                  double prob,
                                                  double *existing)
{
  return provsql_send_set_prob(token, prob, existing, true);
}

void provsql_internal_clear_prob(const pg_uuid_t *token)
{
  provsql_send_set_prob(token, NAN, NULL, false);
}

bool provsql_internal_get_prob_written(const pg_uuid_t *token, double *prob)
{
  char has;
  double stored;

  STARTWRITEM();
  ADDWRITEM("q", char);
  ADDWRITEDB();
  ADDWRITEM(token, pg_uuid_t);

  provsql_shmem_lock_exclusive();
  if(!SENDWRITEM() || !READB(has, char) || !READB(stored, double)) {
    provsql_shmem_unlock();
    provsql_error("Cannot communicate with pipe (message type q)");
  }
  provsql_shmem_unlock();

  if(prob)
    *prob = stored;
  return has != 0;
}

void provsql_internal_create_gate_with(const pg_uuid_t *token, gate_type type,
                                       unsigned nb_children,
                                       const pg_uuid_t *children,
                                       bool has_infos, unsigned info1,
                                       unsigned info2, const char *extra)
{
  char flag = has_infos ? 1 : 0;
  unsigned len = extra != NULL ? (unsigned) strlen(extra) : 0;
  size_t total = sizeof(char) + 2 * sizeof(Oid) + sizeof(pg_uuid_t)
                 + sizeof(gate_type) + sizeof(unsigned)
                 + nb_children * sizeof(pg_uuid_t)
                 + sizeof(char) + 3 * sizeof(unsigned) + len;
  char *msg = palloc(total);
  char *p = msg;
  unsigned i;

  *p++ = 'G';
  memcpy(p, &MyDatabaseId, sizeof(Oid)); p += sizeof(Oid);
  memcpy(p, &MyDatabaseTableSpace, sizeof(Oid)); p += sizeof(Oid);
  memcpy(p, token, sizeof(pg_uuid_t)); p += sizeof(pg_uuid_t);
  memcpy(p, &type, sizeof(gate_type)); p += sizeof(gate_type);
  memcpy(p, &nb_children, sizeof(unsigned)); p += sizeof(unsigned);
  for(i=0; i<nb_children; ++i) {
    memcpy(p, &children[i], sizeof(pg_uuid_t));
    p += sizeof(pg_uuid_t);
  }
  *p++ = flag;
  memcpy(p, &info1, sizeof(unsigned)); p += sizeof(unsigned);
  memcpy(p, &info2, sizeof(unsigned)); p += sizeof(unsigned);
  memcpy(p, &len, sizeof(unsigned)); p += sizeof(unsigned);
  if(len > 0)
    memcpy(p, extra, len);

  circuit_cache_create_gate(*token, type, nb_children, children);
  provsql_before_store_write(msg, total);

  /* The message goes down the pipe as it is: in one write when it fits, so
     that it is atomic and the shared lock is enough; in PIPE_BUF pieces
     under the exclusive lock otherwise. */
#ifdef PROVSQL_INPROCESS_STORE
  provsql_shmem_lock_shared();
  if(!provsql_inproc_send(msg, total)) {
    provsql_shmem_unlock();
    provsql_error("Cannot write to pipe (message type G)");
  }
  provsql_shmem_unlock();
#else
  if(total <= PIPE_BUF) {
    provsql_shmem_lock_shared();
    if(!provsql_write_all(provsql_shared_state->pipebmw, msg, total)) {
      provsql_shmem_unlock();
      provsql_error("Cannot write to pipe (message type G)");
    }
    provsql_shmem_unlock();
  } else {
    size_t left = total;
    p = msg;
    provsql_shmem_lock_exclusive();
    while(left > 0) {
      size_t chunk = left > PIPE_BUF ? PIPE_BUF : left;
      if(!provsql_write_all(provsql_shared_state->pipebmw, p, chunk)) {
        provsql_shmem_unlock();
        provsql_error("Cannot write to pipe (message type G)");
      }
      p += chunk;
      left -= chunk;
    }
    provsql_shmem_unlock();
  }
#endif
  pfree(msg);
}



PG_FUNCTION_INFO_V1(create_gate);
/** @brief PostgreSQL-callable wrapper for create_gate(). */
Datum create_gate(PG_FUNCTION_ARGS)
{
  pg_uuid_t *token = DatumGetUUIDP(PG_GETARG_DATUM(0));
  Oid oid_type = PG_GETARG_INT32(1);
  ArrayType *children = PG_ARGISNULL(2)?NULL:PG_GETARG_ARRAYTYPE_P(2);
  unsigned nb_children = 0;
  gate_type type = gate_invalid;
  constants_t constants;
  pg_uuid_t *children_data;

  if(PG_ARGISNULL(0) || PG_ARGISNULL(1))
    provsql_error("Invalid NULL value passed to create_gate");

  if(children) {
    if(ARR_NDIM(children) > 1)
      provsql_error("Invalid multi-dimensional array passed to create_gate");
    if(array_contains_nulls(children))
      provsql_error("create_gate: children array must not contain NULL "
                    "elements (filter them out before calling)");
    if(ARR_NDIM(children) == 1)
      nb_children = *ARR_DIMS(children);
  }

  constants=get_constants(true);

  for(int i=0; i<nb_gate_types; ++i) {
    if(constants.GATE_TYPE_TO_OID[i]==oid_type) {
      type = i;
      break;
    }
  }
  if(type == gate_invalid) {
    provsql_error("Invalid gate type");
  }

  if(nb_children>0)
    children_data = (pg_uuid_t*) ARR_DATA_PTR(children);
  else
    children_data = NULL;

  if(PG_NARGS() > 3) {
    /* create_gate(token, type, children, info1, info2, extra): the gate
       and what it records in one unanswered message. */
    bool has_infos = !PG_ARGISNULL(3) || !PG_ARGISNULL(4);
    unsigned info1 = PG_ARGISNULL(3) ? 0 : (unsigned) PG_GETARG_INT32(3);
    unsigned info2 = PG_ARGISNULL(4) ? 0 : (unsigned) PG_GETARG_INT32(4);
    char *extra = PG_ARGISNULL(5) ? NULL : text_to_cstring(PG_GETARG_TEXT_PP(5));

    provsql_internal_create_gate_with(token, type, nb_children, children_data,
                                      has_infos, info1, info2, extra);
    PG_RETURN_VOID();
  }

  provsql_internal_create_gate(token, type, nb_children, children_data);

  PG_RETURN_VOID();
}

/* set_infos and set_extra: the SQL functions are gone (a gate is created
   with what it records), but the install scripts of earlier versions bind
   these symbols, and an upgrade runs them.  What they send is applied
   write-once and not answered, like everything a backend writes. */
static void send_unanswered(const char *msg, size_t len)
{
#ifdef PROVSQL_INPROCESS_STORE
  if(!provsql_inproc_send(msg, len))
    provsql_error("Cannot write to pipe (message type %c)", msg[0]);
#else
  if(len > PIPE_BUF)
    provsql_error("message type %c too long", msg[0]);
  provsql_shmem_lock_shared();
  if(!provsql_write_all(provsql_shared_state->pipebmw, msg, len)) {
    provsql_shmem_unlock();
    provsql_error("Cannot write to pipe (message type %c)", msg[0]);
  }
  provsql_shmem_unlock();
#endif
}

PG_FUNCTION_INFO_V1(set_infos);
/** @brief Entry point of the @c set_infos of earlier versions' scripts. */
Datum set_infos(PG_FUNCTION_ARGS)
{
  pg_uuid_t *token = DatumGetUUIDP(PG_GETARG_DATUM(0));
  unsigned info1 = PG_ARGISNULL(1) ? 0 : (unsigned) PG_GETARG_INT32(1);
  unsigned info2 = PG_ARGISNULL(2) ? 0 : (unsigned) PG_GETARG_INT32(2);
  char msg[sizeof(char) + 2 * sizeof(Oid) + sizeof(pg_uuid_t) + 2 * sizeof(unsigned)];
  char *p = msg;

  if(PG_ARGISNULL(0))
    PG_RETURN_VOID();
  *p++ = 'I';
  memcpy(p, &MyDatabaseId, sizeof(Oid)); p += sizeof(Oid);
  memcpy(p, &MyDatabaseTableSpace, sizeof(Oid)); p += sizeof(Oid);
  memcpy(p, token, sizeof(pg_uuid_t)); p += sizeof(pg_uuid_t);
  memcpy(p, &info1, sizeof(unsigned)); p += sizeof(unsigned);
  memcpy(p, &info2, sizeof(unsigned));
  provsql_before_store_write(msg, sizeof(msg));
  send_unanswered(msg, sizeof(msg));
  PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(set_extra);
/** @brief Entry point of the @c set_extra of earlier versions' scripts. */
Datum set_extra(PG_FUNCTION_ARGS)
{
  pg_uuid_t *token = DatumGetUUIDP(PG_GETARG_DATUM(0));
  char *str = text_to_cstring(PG_GETARG_TEXT_PP(1));
  unsigned len = (unsigned) strlen(str);
  size_t total = sizeof(char) + 2 * sizeof(Oid) + sizeof(pg_uuid_t) + sizeof(unsigned) + len;
  char *msg = palloc(total);
  char *p = msg;

  *p++ = 'E';
  memcpy(p, &MyDatabaseId, sizeof(Oid)); p += sizeof(Oid);
  memcpy(p, &MyDatabaseTableSpace, sizeof(Oid)); p += sizeof(Oid);
  memcpy(p, token, sizeof(pg_uuid_t)); p += sizeof(pg_uuid_t);
  memcpy(p, &len, sizeof(unsigned)); p += sizeof(unsigned);
  memcpy(p, str, len);
  provsql_before_store_write(msg, total);
  send_unanswered(msg, total);
  pfree(msg);
  pfree(str);
  PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(get_extra);
/** @brief PostgreSQL-callable wrapper for get_extra(). */
Datum get_extra(PG_FUNCTION_ARGS)
{
  pg_uuid_t *token = DatumGetUUIDP(PG_GETARG_DATUM(0));
  text *result;
  unsigned len;

  if(PG_ARGISNULL(0))
    PG_RETURN_NULL();

  STARTWRITEM();
  ADDWRITEM("e", char);
  ADDWRITEDB();
  ADDWRITEM(token, pg_uuid_t);

  provsql_shmem_lock_exclusive();

  if(!SENDWRITEM() || !READB(len, unsigned)) {
    provsql_shmem_unlock();
    provsql_error("Cannot communicate with pipe (message type e)");
  }

  result = palloc(len + VARHDRSZ);
  SET_VARSIZE(result, VARHDRSZ + len);

  if(!READB_BYTES(VARDATA(result), len)) {
    provsql_shmem_unlock();
    provsql_error("Cannot communicate with pipe (message type e)");
  }

  provsql_shmem_unlock();

  PG_RETURN_TEXT_P(result);
}

PG_FUNCTION_INFO_V1(get_nb_gates);
/** @brief PostgreSQL-callable wrapper for get_nb_gates(). */
Datum get_nb_gates(PG_FUNCTION_ARGS)
{
  unsigned long nb;

  STARTWRITEM();
  ADDWRITEM("n", char);
  ADDWRITEDB();

  provsql_shmem_lock_exclusive();

  if(!SENDWRITEM() || !READB(nb, unsigned long)) {
    provsql_shmem_unlock();
    provsql_error("Cannot communicate with pipe (message type n)");
  }

  provsql_shmem_unlock();

  PG_RETURN_INT64((long) nb);
}

PG_FUNCTION_INFO_V1(get_children);
/** @brief PostgreSQL-callable wrapper for get_children(). */
Datum get_children(PG_FUNCTION_ARGS)
{
  pg_uuid_t *token = DatumGetUUIDP(PG_GETARG_DATUM(0));
  ArrayType *result = NULL;
  unsigned nb_children;
  pg_uuid_t *children;
  Datum *children_ptr;
  constants_t constants;

  if(PG_ARGISNULL(0))
    PG_RETURN_NULL();

  nb_children = circuit_cache_get_children(*token, &children);

  if(!children) {
    STARTWRITEM();
    ADDWRITEM("c", char);
    ADDWRITEDB();
    ADDWRITEM(token, pg_uuid_t);

    provsql_shmem_lock_exclusive();

    if(!SENDWRITEM()) {
      provsql_shmem_unlock();
      provsql_error("Cannot write to pipe (message type c)");
    }

    if(!READB(nb_children, unsigned)) {
      provsql_shmem_unlock();
      provsql_error("Cannot read response from pipe (message type c)");
    }

    children=calloc(nb_children, sizeof(pg_uuid_t));

    if(!READB_BYTES(children, nb_children*sizeof(pg_uuid_t))) {
      provsql_shmem_unlock();
      provsql_error("Cannot read from pipe (message type c)");
    }
    provsql_shmem_unlock();

    /* Skip caching when the worker reports zero children: we cannot
     * distinguish a real zero-child gate (input/zero/one/...) from a
     * token unknown to the worker, and caching the latter poisons
     * subsequent create_gate() calls in this session. */
    if(nb_children > 0)
      circuit_cache_create_gate(*token, gate_invalid, nb_children, children);
  }

  children_ptr = palloc(nb_children * sizeof(Datum));
  for(unsigned i=0; i<nb_children; ++i)
    children_ptr[i] = UUIDPGetDatum(&children[i]);

  constants=get_constants(true);
  result = construct_array(
    children_ptr,
    nb_children,
    constants.OID_TYPE_UUID,
    16,
    false,
    'c');
  pfree(children_ptr);
  free(children);

  PG_RETURN_ARRAYTYPE_P(result);
}

PG_FUNCTION_INFO_V1(get_prob);
/** @brief PostgreSQL-callable wrapper for get_prob(). */
Datum get_prob(PG_FUNCTION_ARGS)
{
  pg_uuid_t *token = DatumGetUUIDP(PG_GETARG_DATUM(0));
  double result;

  if(PG_ARGISNULL(0))
    PG_RETURN_NULL();

  STARTWRITEM();
  ADDWRITEM("p", char);
  ADDWRITEDB();
  ADDWRITEM(token, pg_uuid_t);

  provsql_shmem_lock_exclusive();

  if(!SENDWRITEM() || !READB(result, double)) {
    provsql_shmem_unlock();
    provsql_error("Cannot communicate with pipe (message type p)");
  }

  provsql_shmem_unlock();

  if(isnan(result))
    PG_RETURN_NULL();
  else
    PG_RETURN_FLOAT8(result);
}

void provsql_internal_get_infos(const pg_uuid_t *token,
                                unsigned *info1, unsigned *info2)
{
  STARTWRITEM();
  ADDWRITEM("i", char);
  ADDWRITEDB();
  ADDWRITEM(token, pg_uuid_t);

  provsql_shmem_lock_exclusive();

  if(!SENDWRITEM() || !READB(*info1, int) || !READB(*info2, int)) {
    provsql_shmem_unlock();
    provsql_error("Cannot communicate with pipe (message type i)");
  }

  provsql_shmem_unlock();
}

char *provsql_internal_get_extra(const pg_uuid_t *token)
{
  text *t = DatumGetTextPP(DirectFunctionCall1(get_extra,
                                               UUIDPGetDatum(token)));
  return text_to_cstring(t);
}

PG_FUNCTION_INFO_V1(get_infos);
/** @brief PostgreSQL-callable wrapper for get_infos(). */
Datum get_infos(PG_FUNCTION_ARGS)
{
  pg_uuid_t *token = DatumGetUUIDP(PG_GETARG_DATUM(0));
  unsigned info1 =0, info2 = 0;

  if(PG_ARGISNULL(0))
    PG_RETURN_NULL();

  provsql_internal_get_infos(token, &info1, &info2);

  {
    TupleDesc tupdesc;
    Datum values[2];
    bool nulls[2] = {false, false};

    get_call_result_type(fcinfo,NULL,&tupdesc);
    tupdesc = BlessTupleDesc(tupdesc);

    values[0] = Int32GetDatum(info1);
    values[1] = Int32GetDatum(info2);

    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
  }
}
