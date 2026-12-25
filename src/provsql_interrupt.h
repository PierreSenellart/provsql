/**
 * @file provsql_interrupt.h
 * @brief Cancellation of the long C++ evaluation loops.
 *
 * A query cancel or a @c statement_timeout reaches the backend as a SIGINT.
 * While an evaluation runs, the entry point installs
 * @c provsql_sigint_handler, which sets @c provsql_interrupted (and PG's own
 * cancel flags); the loops poll it with @c provsql_poll_interrupt and throw,
 * unwinding the C++ stack (and freeing what it holds) instead of a
 * @c longjmp through it.  The entry point restores the previous handler,
 * then lets @c CHECK_FOR_INTERRUPTS raise PG's native cancel (57014).
 *
 * An entry point does so as
 * @code
 *   try {
 *     provsql_interrupt_scope interrupt_scope;
 *     ...
 *   } catch (const std::exception &e) {
 *     provsql_cancel_if_interrupted();
 *     provsql_error("...: %s", e.what());
 *   }
 * @endcode
 * the scope restoring the handler as the @c try is left.
 *
 * The same polls enforce @c provsql.max_memory: every few thousand of them,
 * and at least every few tens of milliseconds (a loop may take few, costly
 * steps), the backend's resident memory is compared with what it was at the
 * first evaluation of the statement, and past the budget the evaluation
 * stops with an error, as it does on a cancel.
 * The handler is defined in @c provsql_interrupt.cpp.
 */
#ifndef PROVSQL_INTERRUPT_H
#define PROVSQL_INTERRUPT_H

#include "Circuit.h"

extern "C" {
/** Set by @c provsql_sigint_handler: this backend received a cancel. */
extern bool provsql_interrupted;

/**
 * @brief Whether a @c provsql_interrupt_scope is alive: within a ProvSQL
 *        evaluation, where an error raised by @c longjmp would skip C++
 *        frames.
 */
bool provsql_in_evaluation(void);

/**
 * @brief SIGINT handler setting @c provsql_interrupted, and PG's cancel
 *        flags as PG's own @c StatementCancelHandler does.
 */
void provsql_sigint_handler(int);

/**
 * @brief SIGTERM handler setting @c provsql_interrupted, then running
 *        PG's own (@c die), so that a terminated backend stops its
 *        evaluation as a cancelled one does.
 */
void provsql_sigterm_handler(int);

/**
 * @brief Raise PG's cancel if the evaluation stopped for one; nothing
 *        otherwise.  Called in a @c catch, once the scope is gone.
 */
void provsql_cancel_if_interrupted(void);

/** @c provsql.max_memory, in MB (0: no limit). */
extern int provsql_max_memory;

/** Polls since the last check of the memory budget. */
extern unsigned provsql_poll_count;

/**
 * @brief Throw if the evaluations of the statement have made the backend's
 *        resident memory grow by more than @c provsql.max_memory.
 */
void provsql_check_memory(void);

/**
 * @brief Throw if @p extra more bytes would take the evaluations of the
 *        statement past @c provsql.max_memory: before a large copy, such
 *        as that of a result into a PostgreSQL value.
 */
void provsql_check_memory_for(size_t extra);

/**
 * @brief Whether the last check of the memory budget is old enough for
 *        another, whatever the number of polls since.
 */
bool provsql_memory_check_due(void);

/**
 * @brief Throw if a text value of @p bytes is past what PostgreSQL can
 *        hold in a value (1 GB), with @p message as error: a rendering of
 *        a circuit, which writes out a sub-circuit shared by several gates
 *        at each of them, can grow exponentially with the circuit.
 */
void provsql_check_result_size(size_t bytes, const char *message);

/** @brief Whether the evaluation stopped at a resource limit
 *  (@c provsql_limit_exceeded), not yet raised.  A @c catch that would
 *  otherwise carry on must let it through, unless it carries on with another
 *  method, itself subject to the limit, whose answer is as good as the one
 *  requested: see @c provsql_limit_clear. */
bool provsql_limit_pending(void);

/** @brief Whether @c provsql.max_memory is the limit pending. */
bool provsql_memory_limit_pending(void);

/** @brief Forget the limit pending: a method stopped at it, but another one
 *  has produced the result. */
void provsql_limit_clear(void);

/** @brief The size of the largest text value PostgreSQL holds, in bytes. */
size_t provsql_max_result_size(void);

/**
 * @brief How much the backend's resident memory has grown since the first
 *        evaluation of the statement, in bytes (0 before it).  An external
 *        tool's memory is counted against the same budget, added to this.
 */
size_t provsql_memory_used(void);

/**
 * @brief Stop the evaluation at a resource limit (@c provsql.max_memory,
 *        @c provsql.max_worlds): throws, like a cancel, after recording the
 *        limit, which @c provsql_cancel_if_interrupted then raises as a
 *        @c program_limit_exceeded error (54000) with @p tag on its DETAIL
 *        line and @p hint as its HINT, instead of an internal error.
 */
void provsql_limit_exceeded(const char *tag, const char *message,
                            const char *hint);
}

/**
 * @brief The SIGINT handler installed for the lifetime of the object, the
 *        previous one restored as it ends (a C++ exception included).
 */
class provsql_interrupt_scope
{
  void (*prev_)(int); ///< The SIGINT handler to restore
  void (*prev_term_)(int); ///< The SIGTERM handler to restore

public:
  provsql_interrupt_scope();
  ~provsql_interrupt_scope();
  provsql_interrupt_scope(const provsql_interrupt_scope &) = delete;
  provsql_interrupt_scope &operator=(const provsql_interrupt_scope &) = delete;
};


/**
 * @brief Thrown by @c provsql_limit_exceeded for @c provsql.max_memory: unlike
 *        a method that overran its time budget, one that hit this limit would
 *        hit it again if given more time.
 */
class MemoryLimitExceeded : public CircuitException
{
public:
  using CircuitException::CircuitException;
};

/** @brief Throw where an evaluation is to stop, its query cancelled. */
inline void provsql_poll_interrupt()
{
  if (provsql_interrupted)
    throw CircuitException("Interrupted");
  if (provsql_max_memory > 0 &&
      ((++provsql_poll_count & 4095) == 0 || provsql_memory_check_due()))
    provsql_check_memory();
}

#endif /* PROVSQL_INTERRUPT_H */
