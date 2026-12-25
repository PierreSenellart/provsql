/**
 * @file external_tool.cpp
 * @brief Implementation of the external-tool helpers.
 *
 * Reads the @c provsql.tool_search_path GUC (exposed as
 * @c provsql_tool_search_path) and uses it both to extend @c $PATH around
 * @c system() and to drive the pre-flight @c find_external_tool() lookup.
 */
extern "C" {
#include "postgres.h"
#include "provsql_utils.h"
#include "miscadmin.h"

#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
}

#include "external_tool.h"
#include "Circuit.h"
#include "ToolRegistry.h"
#include "process_memory.h"
#include "provsql_interrupt.h"
#include "provsql_config.h"

#include <algorithm>
#include <chrono>
#include <string>

// PATH that /bin/sh resolves binaries against when the environment has no
// PATH set. PostgreSQL backends inherit no PATH from systemd, so
// getenv("PATH") is NULL inside the server; without an explicit fallback,
// setting PATH to "<GUC>" alone would mask /usr/local/bin and friends
// (dash's compiled-in default), making the GUC-set case strictly narrower
// than the GUC-empty case. Matches dash's _PATH_STDPATH on Debian/Ubuntu
// and bash's default on macOS.
static const char *DEFAULT_PATH =
    "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";

/*
 * Run @p cmdline via @c /bin/sh @c -c in its OWN process group, polling for
 * a query cancel / backend termination while it runs.  Returns a wait(2)
 * status (so @c WIFEXITED / @c WIFSIGNALED / @c WEXITSTATUS decode exactly
 * as the old @c system() return did), or -1 if @c fork failed.
 *
 * Why not @c system(): it runs the child in the BACKEND's process group,
 * and statement_timeout / pg_cancel_backend deliver SIGINT to that group
 * (PostgreSQL backends @c setsid, and @c StatementTimeoutHandler does
 * @c kill(-MyProcPid, SIGINT)).  A well-behaved tool dies on it, but a tool
 * that catches/ignores SIGINT -- or that forks a worker into another
 * process group, as KCBox/Panini does -- survives, so the timeout is
 * silently not honoured (a single long OBDD compile runs unbounded).  Here
 * the child leads its own process group, and when a cancel/terminate is
 * pending we @c SIGKILL that whole group: uncatchable, and it reaches any
 * forked workers.  The pending interrupt is then raised by the
 * @c CHECK_FOR_INTERRUPTS() in @c run_external_tool, with the child reaped.
 */
/** Set by @c run_in_own_pgroup when it killed a tool that took the
 *  statement past @c provsql.max_memory. */
static bool tool_memory_exceeded = false;

/** Time limit, in ms, of the innermost @c ExternalToolTimeLimit scope (0:
 *  none). */
static double tool_time_limit_ms = 0.;

/** Set by @c run_in_own_pgroup when it killed a tool that ran past
 *  @c tool_time_limit_ms. */
static bool tool_time_exceeded = false;

ExternalToolTimeLimit::ExternalToolTimeLimit(double ms)
  : saved_(tool_time_limit_ms)
{
  tool_time_limit_ms = ms > 0. ? ms : 0.;
}

ExternalToolTimeLimit::~ExternalToolTimeLimit()
{
  tool_time_limit_ms = saved_;
}

static int run_in_own_pgroup(const std::string &cmdline)
{
#ifdef PROVSQL_NO_SUBPROCESS
  /* No subprocesses in the WASM sandbox.  Mirror fork()'s failure return
     so find_external_tool() reports "not found" and callers fall back to
     the in-process compiler. */
  (void) cmdline;
  return -1;
#else
  fflush(NULL);                       /* flush stdio before fork, like system() */

  pid_t child = fork();
  if (child < 0)
    return -1;                        /* mirror system()'s failure return */

  if (child == 0) {
    /* Child: lead a new process group so a later killpg targets this whole
     * subtree (including tools that fork their own workers) and never the
     * backend.  exec resets caught signals to default, so SIGINT / SIGTERM
     * / SIGKILL terminate the tool normally. */
    setpgid(0, 0);
    execl("/bin/sh", "sh", "-c", cmdline.c_str(), (char *) NULL);
    _exit(127);                       /* exec failed: shell-style "not found" */
  }

  /* Parent: close the setpgid race (whichever process runs first wins). */
  setpgid(child, child);

  int status = 0;
  unsigned polls = 0;
  long wait_us = 200;                 /* doubles up to 10 ms */
  const auto started = std::chrono::steady_clock::now();
  for (;;) {
    pid_t w = waitpid(child, &status, WNOHANG);
    if (w == child)
      break;                          /* tool finished; status is set */
    if (w < 0 && errno != EINTR) {
      status = -1;                    /* unexpected; surface as failure */
      break;
    }
    /* A pending query cancel (statement_timeout, pg_cancel_backend) or
     * backend termination (pg_terminate_backend / SIGTERM) must stop the
     * tool now.  Kill its whole process group hard and reap it.  We do NOT
     * call CHECK_FOR_INTERRUPTS() while the child is alive: a throw there
     * would leak the running child as an orphan -- the very bug being
     * fixed.  The caller's CHECK_FOR_INTERRUPTS() (below) raises the
     * pending interrupt once the child is reaped. */
    if (QueryCancelPending || ProcDiePending) {
      killpg(child, SIGKILL);
      pid_t r;
      do { r = waitpid(child, &status, 0); } while (r < 0 && errno == EINTR);
      break;
    }
    /* provsql.max_memory: about every 100 ms, the resident memory of the tool and
     * of the processes it forked (its process group), with what the
     * statement's evaluations have added to the backend; past the budget,
     * the group is killed as on a cancel. */
    if (provsql_max_memory > 0 && ++polls % 10 == 0 &&
        provsql_memory_used() + provsql_process_group_rss(child) >
          (std::size_t)provsql_max_memory * 1024 * 1024) {
      killpg(child, SIGKILL);
      pid_t r;
      do { r = waitpid(child, &status, 0); } while (r < 0 && errno == EINTR);
      tool_memory_exceeded = true;
      break;
    }
    /* The time limit of an ExternalToolTimeLimit scope: past it, the group
     * is killed as on a cancel, and run_external_tool reports it. */
    if (tool_time_limit_ms > 0. &&
        std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - started).count()
          > tool_time_limit_ms) {
      killpg(child, SIGKILL);
      pid_t r;
      do { r = waitpid(child, &status, 0); } while (r < 0 && errno == EINTR);
      tool_time_exceeded = true;
      break;
    }
    /* An arriving signal wakes us via EINTR.  Short waits first, not to delay
     * the answer of a tool that takes a few ms. */
    pg_usleep(wait_us);
    wait_us = std::min(2 * wait_us, 10000L);
  }
  return status;
#endif /* PROVSQL_NO_SUBPROCESS */
}

int run_external_tool(const std::string &cmdline) {
  bool override_path = (provsql_tool_search_path != NULL
                        && provsql_tool_search_path[0] != '\0');
  std::string saved_path;
  bool had_path = false;

  if (override_path) {
    const char *cur = getenv("PATH");
    if (cur != NULL) {
      saved_path = cur;
      had_path = true;
    }
    std::string new_path(provsql_tool_search_path);
    new_path += ':';
    new_path += had_path ? saved_path : DEFAULT_PATH;
    setenv("PATH", new_path.c_str(), 1);
  }

  tool_memory_exceeded = false;
  tool_time_exceeded = false;
  int rv = run_in_own_pgroup(cmdline);

  if (override_path) {
    if (had_path)
      setenv("PATH", saved_path.c_str(), 1);
    else
      unsetenv("PATH");
  }

  /* If a cancel/terminate fired while the tool ran, run_in_own_pgroup has
   * already killed and reaped it; raise the interrupt now (cleanly, with no
   * child left running) so it surfaces as query-cancelled rather than being
   * masked by a downstream "tool killed by signal" error.  A no-op when no
   * interrupt is pending. */
  CHECK_FOR_INTERRUPTS();

  if (tool_memory_exceeded) {
    tool_memory_exceeded = false;
    provsql_limit_exceeded(
      "memory-limit",
      ("an external tool took the evaluation past provsql.max_memory (" +
       std::to_string(provsql_max_memory) + " MB) and was stopped").c_str(),
      "Raise provsql.max_memory (e.g., SET provsql.max_memory = '2GB'), or "
      "set it to 0 for no limit.");
  }

  if (tool_time_exceeded) {
    tool_time_exceeded = false;
    throw ExternalToolTimeout(
            "an external tool was stopped after " +
            std::to_string(static_cast<long>(tool_time_limit_ms)) +
            " ms, the time the cheapest alternative was expected to take");
  }

  return rv;
}

std::string find_external_tool(const std::string &name) {
  // Path-like names (containing '/') are tested directly without any
  // search-path walk; this matches POSIX execvp semantics.
  if (name.find('/') != std::string::npos)
    return access(name.c_str(), X_OK) == 0 ? name : "";

#ifdef PROVSQL_NO_SUBPROCESS
  return "";
#else
  // Search the PATH a tool is run with (see run_external_tool): the
  // directories of provsql.tool_search_path, then those of the environment,
  // or the shell's default.  The lookup is done here rather than by a shell
  // (`command -v`): all the registered tools are looked up when none is
  // installed, at each evaluation, and a process for each took ~10 ms.  Being
  // cheap, it is not cached, so that a tool installed or removed during the
  // session is noticed.
  std::string path;
  if (provsql_tool_search_path != NULL && provsql_tool_search_path[0] != '\0')
    path = std::string(provsql_tool_search_path) + ':';
  const char *env = getenv("PATH");
  path += (env != NULL) ? env : DEFAULT_PATH;

  for (std::size_t start = 0; start <= path.size(); ) {
    const std::size_t end = std::min(path.find(':', start), path.size());
    // An empty entry is the current directory
    const std::string dir =
      end > start ? path.substr(start, end - start) : std::string(".");
    const std::string file = dir + '/' + name;
    struct stat st;
    if (stat(file.c_str(), &st) == 0 && S_ISREG(st.st_mode)
        && access(file.c_str(), X_OK) == 0)
      return name;
    start = end + 1;
  }
  return "";
#endif
}

std::string format_external_tool_status(int rv, const std::string &tool) {
  if (rv == 0)
    return "";
  if (rv == -1)
    return tool + " could not be invoked (system() returned -1)";
  if (WIFSIGNALED(rv))
    return tool + " terminated by signal "
           + std::to_string(WTERMSIG(rv));
  if (WIFEXITED(rv)) {
    int code = WEXITSTATUS(rv);
    if (code == 127)
      return tool + " was not found at runtime (shell exit 127); "
             "install it or add its directory to provsql.tool_search_path";
    if (code == 126)
      return tool + " is not executable (shell exit 126); "
             "check permissions on the binary";
    return tool + " exited with status " + std::to_string(code);
  }
  return tool + " failed with raw status " + std::to_string(rv);
}

bool toolAvailable(const provsql::ToolRecord &rec) {
  if (rec.kind == "kcmcp")
    return !rec.endpoint.empty();
  if (!rec.binary.empty() && find_external_tool(rec.binary).empty())
    return false;
  for (const std::string &dep : rec.dependencies)
    if (find_external_tool(dep).empty())
      return false;
  return true;
}
