/**
 * @file provsql_mmap.h
 * @brief Background worker and IPC primitives for mmap-backed circuit storage.
 *
 * ProvSQL persists the provenance circuit in memory-mapped files so that
 * data survives transaction boundaries and is shared across backend
 * processes.  Because multiple backends may create gates concurrently, a
 * dedicated PostgreSQL background worker (@c provsql_mmap_worker) is the
 * sole writer to those files; normal backends communicate with it through
 * a pair of anonymous pipes described in @c provsqlSharedState.
 *
 * This header exposes:
 * - Functions to register, start, and manage the background worker.
 * - A set of pipe I/O macros (@c READM, @c READB, @c WRITEB, @c WRITEM)
 *   that wrap @c read()/@c write() calls on the inter-process pipes.
 * - A buffered-write interface (@c STARTWRITEM, @c ADDWRITEM, @c SENDWRITEM)
 *   that batches multiple fields into a single @c write() to stay within
 *   the atomic @c PIPE_BUF guarantee.
 */
#ifndef PROVSQL_MMAP_H
#define PROVSQL_MMAP_H

#include "limits.h"
#include <unistd.h>

#include "postgres.h"
#include "provsql_utils.h"
#include "provsql_config.h"

/**
 * @brief Entry point for the ProvSQL mmap background worker.
 *
 * Called by the postmaster when it launches the background worker.
 * Enters the main loop (@c provsql_mmap_main_loop()) and never returns
 * normally.  The single @c Datum argument is required by the
 * background-worker API but is not used.
 */
void provsql_mmap_worker(Datum);

/**
 * @brief Register the ProvSQL mmap background worker with PostgreSQL.
 *
 * Must be called from the extension's @c _PG_init() function so that
 * the postmaster starts the worker on the next connection.
 */
void RegisterProvSQLMMapWorker(void);

/**
 * @brief Initialise the circuit store.
 *
 * Called once by the background worker at startup.  The per-database
 * files themselves are opened lazily, on the first message for their
 * database.
 */
void initialize_provsql_mmap(void);

/**
 * @brief Unmap and close the mmap files.
 *
 * Called by the background worker on shutdown to release resources and
 * ensure all dirty pages are synced to disk via @c msync().
 */
void destroy_provsql_mmap(void);

/**
 * @brief Main processing loop of the mmap background worker.
 *
 * Waits for gate-creation requests from backend processes, processes them
 * by writing to the mmap files, and handles SIGTERM for graceful shutdown.
 */
void provsql_mmap_main_loop(void);

/**
 * @brief How long the worker waits after a write before forcing the store
 *        to stable storage.
 *
 * The circuit store is outside PostgreSQL's WAL, so a committed
 * transaction's gates can still be sitting in the kernel's page cache
 * when the machine loses power.  Forcing them out this long after the
 * last write bounds the loss, the way @c synchronous_commit @c = @c off
 * bounds the heap's; @c provsql.store_synchronous_commit removes it entirely,
 * at the price of one flush per store-writing transaction.
 */
#define PROVSQL_STORE_FLUSH_INTERVAL_MS 200

/**
 * @brief What @c provsql.circuit_cleanup() reports.
 *
 * The three "before" figures are the store's size when the clean-up
 * started; the three "after" figures are the size of the rebuilt store
 * (or, on a dry run, only the live gate count, the rest being 0 -- the
 * wire and byte totals of a rewrite are not known without doing it).
 */
typedef struct provsql_cleanup_result {
  uint64 gates_before;  ///< Gate records before
  uint64 gates_after;   ///< Gate records kept
  uint64 wires_before;  ///< Child wires before
  uint64 wires_after;   ///< Child wires kept
  uint64 extra_before;  ///< Annotation bytes before
  uint64 extra_after;   ///< Annotation bytes kept
} provsql_cleanup_result;

/**
 * @brief Ask the worker to rebuild this database's store, keeping only
 *        what @p roots reach.
 *
 * The caller must hold the database exclusively; see
 * @c provsql.circuit_cleanup in @c circuit_cleanup.c.
 */
void provsql_circuit_cleanup_request(bool dry_run, const pg_uuid_t *roots,
                                     int64 nb_roots,
                                     provsql_cleanup_result *out);

/** @brief Force every open circuit to stable storage. */
void provsql_store_flush(void);

/**
 * @brief Have the worker close the store of the database @p db_oid, if open.
 *
 * Returns once it is closed.  Called when the database is about to be
 * dropped or moved to another tablespace: the worker would otherwise keep the
 * deleted files open.  For a dropped database, this would retain their disk
 * space and, on file systems that keep the deleted files of a process under
 * another name (NFS, FUSE), the directory of the database; for a moved one,
 * what is written afterwards would be lost.
 */
void provsql_store_close(Oid db_oid);

/**
 * @brief Note that this transaction has written to the circuit store.
 *
 * Arms the at-commit sync barrier (@c provsql.store_synchronous_commit) and the
 * @c PREPARE @c TRANSACTION refusal.
 */
void provsql_store_note_write(void);

/** @brief Whether this transaction has written to the circuit store. */
bool provsql_store_written(void);

/**
 * @brief Handle a single IPC message: read its payload and write its reply.
 *
 * The opcode @p c and the message header (@p db_oid and the database's
 * default tablespace @p db_tablespace) have already been consumed by the
 * caller.  Shared by the background-worker main loop (multi-process build)
 * and the synchronous in-process dispatcher.
 */
void provsql_mmap_dispatch(char c, Oid db_oid, Oid db_tablespace);

/**
 * @brief Create a gate from in-extension C/C++ code (cache + worker IPC).
 *
 * Internal entry point behind the SQL-callable @c create_gate(), without
 * Datum marshalling or gate-type-OID lookups; idempotent on
 * already-mapped tokens.
 *
 * @param token          UUID of the gate.
 * @param type           Gate type.
 * @param nb_children    Number of children.
 * @param children_data  Child UUIDs (may be NULL when @p nb_children is 0).
 */
void provsql_internal_create_gate(const pg_uuid_t *token, gate_type type,
                                  unsigned nb_children,
                                  const pg_uuid_t *children_data);

/**
 * @brief Create a gate together with its infos and its text, in one message
 *        that is not answered.
 *
 * For the gates whose address determines what they record (a value gate and
 * its text, an annotation, a comparison and its operator, an aggregate), so
 * that the write-once rule has nothing to refuse and nobody needs to wait for
 * its answer.  @p extra NULL records no text; @p has_infos false records no
 * infos.
 */
void provsql_internal_create_gate_with(const pg_uuid_t *token, gate_type type,
                                       unsigned nb_children,
                                       const pg_uuid_t *children,
                                       bool has_infos, unsigned info1,
                                       unsigned info2, const char *extra);

/**
 * @brief Outcome of a probability write, mirroring
 *        @c MMappedCircuit::SetProbResult across the IPC boundary.
 */
typedef enum provsql_set_prob_result {
  PROVSQL_SET_PROB_NOT_PROB_GATE = 0, ///< The gate carries no probability
  PROVSQL_SET_PROB_WRITTEN       = 1, ///< Written; undo on rollback
  PROVSQL_SET_PROB_UNCHANGED     = 2, ///< Already held exactly this value
  PROVSQL_SET_PROB_ALREADY_SET   = 3  ///< Holds a different value; refused
} provsql_set_prob_result;

/**
 * @brief Write a gate's probability from in-extension C/C++ code.
 *
 * Probabilities are written once (see @c MMappedCircuit::setProb), so
 * this reports which of the four cases applied rather than a bare
 * success flag.  Callers that write a probability on a gate they have
 * just created can treat anything but @c PROVSQL_SET_PROB_NOT_PROB_GATE
 * as success; @c set_prob() itself raises on
 * @c PROVSQL_SET_PROB_ALREADY_SET.
 *
 * Note that this is the raw store operation: it does not record the
 * write in the transaction's undo list.  SQL-level writers go through
 * @c provsql_set_prob_tracked() in @c probability_store.c so a rollback
 * drops what they wrote.
 *
 * @param token     UUID of the gate.
 * @param prob      Probability value in [0,1], or @c NaN to clear.
 * @param existing  On @c PROVSQL_SET_PROB_ALREADY_SET, the stored value.
 */
provsql_set_prob_result provsql_internal_set_prob(const pg_uuid_t *token,
                                                  double prob,
                                                  double *existing);

/**
 * @brief Drop a gate's probability, leaving it as it was before anyone
 *        wrote one.
 *
 * The rollback path of @c probability_store.c, and the only way to unset
 * a probability: there is none from SQL.  Unlike a write it does not arm
 * the at-commit sync barrier -- it runs when the transaction that would
 * have committed is already gone.
 */
void provsql_internal_clear_prob(const pg_uuid_t *token);

/**
 * @brief Report whether a probability has been written on a gate.
 *
 * Distinct from @c get_prob(), which reports the value an evaluation
 * would use and so answers 1 for a gate nobody gave a probability.
 *
 * @param token  UUID of the gate.
 * @param prob   On @c true return, the written probability.
 */
bool provsql_internal_get_prob_written(const pg_uuid_t *token, double *prob);

/**
 * @brief Fetch a gate's type and children, cache-first with a worker
 *        round-trip (and cache fill) on a miss.
 *
 * On return @p *children_out is a @c calloc'd array to be freed by the
 * caller, or @c NULL when the gate has no children.
 */
gate_type provsql_fetch_gate(const pg_uuid_t *token,
                             unsigned *nb_children_out,
                             pg_uuid_t **children_out);

/**
 * @brief Read a gate's @c info1 and @c info2, through the worker.
 */
void provsql_internal_get_infos(const pg_uuid_t *token,
                                unsigned *info1, unsigned *info2);

/**
 * @brief Read a gate's @c extra text, through the worker; @c palloc'd.
 */
char *provsql_internal_get_extra(const pg_uuid_t *token);


#ifdef PROVSQL_INPROCESS_STORE

/**
 * @brief In-process replacement for a pipe write of a complete request.
 *
 * Appends the message in @p buf (@p len bytes) to the request FIFO and runs
 * @c provsql_mmap_dispatch once, leaving any reply in the response FIFO for
 * the caller's @c READB / @c READB_BYTES to consume.
 */
bool provsql_inproc_send(const char *buf, size_t len);

/** Growable shared write buffer used with @c STARTWRITEM / @c ADDWRITEM. */
extern char *buffer;
/** Current write position within @c buffer. */
extern unsigned bufferpos;
/** Allocated capacity of @c buffer. */
extern size_t buffercap;
/** @brief Ensure @c buffer can hold at least @p need bytes. */
void provsql_buffer_ensure(size_t need);

#define READM(var, type)   provsql_fifo_pop (&provsql_shared_state->req,  &(var), sizeof(type))
#define READB(var, type)   provsql_fifo_pop (&provsql_shared_state->resp, &(var), sizeof(type))
#define WRITEB(pvar, type) provsql_fifo_push(&provsql_shared_state->resp, (pvar), sizeof(type))
#define WRITEM(pvar, type) provsql_fifo_push(&provsql_shared_state->req,  (pvar), sizeof(type))

#define READB_BYTES(ptr, n) provsql_fifo_pop (&provsql_shared_state->resp, (ptr), (n))
#define READM_BYTES(ptr, n) provsql_fifo_pop (&provsql_shared_state->req,  (ptr), (n))
#define WRITEB_BYTES(ptr, n) provsql_fifo_push(&provsql_shared_state->resp, (ptr), (n))

#define STARTWRITEM() (bufferpos=0)
#define ADDWRITEM(pvar, type) (provsql_buffer_ensure(bufferpos+sizeof(type)), memcpy(buffer+bufferpos, pvar, sizeof(type)), bufferpos+=sizeof(type))
#define SENDWRITEM() provsql_inproc_send(buffer, bufferpos)

#else

/** @brief Read exactly @p n bytes from @p fd into @p dst; @c false on EOF/error. */
bool provsql_read_all(int fd, void *dst, size_t n);
/** @brief Write the @p n bytes of @p src to @p fd, however many @c write
 *  calls it takes; @c false on error. */
bool provsql_write_all(int fd, const void *src, size_t n);

/**
 * @brief Start a request that may keep the worker busy (the building of a
 *        circuit): no cancel is pending for it yet.  Under the store lock.
 */
void provsql_request_start(void);

/**
 * @brief Wait, under the store lock, until the worker's reply to this
 *        backend's request can be read.
 *
 * A blocked @c read() would not see a cancel, a @c statement_timeout or a
 * terminate: the signal handlers restart it, and interrupts are held with
 * the lock anyway.  The pipe is polled instead; on a cancel, the worker is
 * asked to stop (@c provsql_store_cancel_requested), and the reply, which
 * then comes soon, is still waited for: the caller reads it in full, so
 * that the next request does not take it for its own, and only then, the
 * lock released, gives up.
 *
 * @return whether the statement was cancelled or the backend terminated.
 */
bool provsql_wait_reply(void);

/** Shared write buffer used with @c STARTWRITEM / @c ADDWRITEM / @c SENDWRITEM. */
extern char buffer[PIPE_BUF];
/** Current write position within @c buffer. */
extern unsigned bufferpos;

/**
 * @brief The worker's buffered read of the request pipe: what the pipe
 *        holds is read in one call, and the messages are parsed from the
 *        buffer.  @c false on EOF or error.
 */
bool provsql_worker_read(void *dst, size_t n);
/** @brief Whether the worker's read buffer holds unread bytes, which
 *         @c poll() cannot see. */
bool provsql_worker_buffered(void);
/** @brief Whether store messages spooled during crash recovery remain to be
 *  applied (they come before the pipe). */
bool provsql_worker_spooled(void);
/** @brief Whether the message being applied comes from the replay spool: it
 *  is not answered, nobody waits for it. */
extern bool provsql_worker_from_spool;
/** @brief Where WAL replay writes the store messages while the worker is not
 *  running, relative to the data directory. */
#define PROVSQL_REPLAY_SPOOL "global/provsql_replay_spool"
/** @brief Sync and close the replay spool at the end of WAL replay (the
 *  resource manager's cleanup). */
void provsql_replay_spool_close(void);

/** @brief Read one value of @p type from the background-to-main pipe. */
#define READM(var, type) provsql_worker_read(&var, sizeof(type))
/** @brief Read one value of @p type from the main-to-background pipe. */
#define READB(var, type) provsql_read_all(provsql_shared_state->pipembr, &var, sizeof(type)) // flawfinder: ignore
/** @brief Write one value of @p type to the main-to-background pipe. */
#define WRITEB(pvar, type) provsql_write_all(provsql_shared_state->pipembw, pvar, sizeof(type))
/** @brief Write one value of @p type to the background-to-main pipe. */
#define WRITEM(pvar, type) provsql_write_all(provsql_shared_state->pipebmw, pvar, sizeof(type))

/** @brief Read exactly @p n bytes of a reply from the main-to-background pipe. */
#define READB_BYTES(ptr, n) provsql_read_all(provsql_shared_state->pipembr, (ptr), (n)) // flawfinder: ignore
/** @brief Read exactly @p n bytes of a request from the background-to-main pipe. */
#define READM_BYTES(ptr, n) provsql_worker_read((ptr), (n))
/** @brief Write @p n reply bytes to the main-to-background pipe. */
#define WRITEB_BYTES(ptr, n) provsql_write_all(provsql_shared_state->pipembw, (ptr), (n))

/** @brief Reset the shared write buffer for a new batched write. */
#define STARTWRITEM() (bufferpos=0)
/** @brief Append one value of @p type to the shared write buffer. */
#define ADDWRITEM(pvar, type) (memcpy(buffer+bufferpos, pvar, sizeof(type)), bufferpos+=sizeof(type))
/** @brief Flush the shared write buffer to the background-to-main pipe atomically. */
#define SENDWRITEM() provsql_write_all(provsql_shared_state->pipebmw, buffer, bufferpos)

#endif /* PROVSQL_INPROCESS_STORE */

/**
 * @brief Append the per-message database header to the write buffer.
 *
 * Every request carries the OID of the database it applies to and the
 * OID of that database's default tablespace, so the worker -- which runs
 * outside any transaction and cannot read @c pg_database -- can resolve
 * the directory holding the backing files.  Follows the opcode byte in
 * every message.
 */
#define ADDWRITEDB() (ADDWRITEM(&MyDatabaseId, Oid), ADDWRITEM(&MyDatabaseTableSpace, Oid))

/**
 * @brief Whether the circuit being built should be given up: in the worker,
 *        the backend that asked for it was cancelled (see
 *        @c provsql_wait_reply); in the single-process build, where the
 *        backend builds it itself, its statement was.
 */
bool provsql_store_cancel_requested(void);

#endif /* PROVSQL_COLUMN_NAME */
