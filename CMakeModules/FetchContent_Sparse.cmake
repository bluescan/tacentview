# FetchContent_Sparse (project-local CMake module)
#
# A small extension of CMake's FetchContent that adds support for `git
# sparse-checkout` (partial clone). CMake's own FetchContent / ExternalProject
# has no GIT_SPARSE_CHECKOUT option, so this module drives the sparse clone
# itself at configure time and then registers the result with the real
# FetchContent system via FetchContent_SetPopulated(). The standard
# FetchContent_MakeAvailable(<name>) therefore works unchanged: it sees the
# dependency as already populated, does not attempt a download, and simply
# exposes <name>_SOURCE_DIR / <name>_BINARY_DIR.
#
# This module does NOT modify CMake's own FetchContent.cmake. Pull it in with:
#
#     list(APPEND CMAKE_MODULE_PATH "<source>/CMakeModules")
#     include(FetchContent_Sparse)
#
# Usage:
#
#     FetchContent_Sparse_Declare(
#         myfixtures
#         GIT_REPOSITORY https://github.com/someone/repo.git
#         GIT_TAG        master            # a branch, a tag, OR a commit SHA
#         GIT_SPARSE_CHECKOUT Images       # where to grab from: the 'Images' tree
#         [SOURCE_DIR <dir>]               # where the files land; default ${FETCHCONTENT_BASE_DIR}/myfixtures-src
#         [QUIET]
#     )
#     FetchContent_MakeAvailable(myfixtures)
#
# GIT_SPARSE_CHECKOUT names the path(s) in the repository to fetch (a directory
# such as 'Images', or a single file such as 'README.md'), i.e. where to grab the
# files FROM. SOURCE_DIR is the final destination: each listed path is placed
# there under its OWN name, keeping the repository's tree structure intact, so
#     GIT_SPARSE_CHECKOUT CSV FileSystem Images   +   SOURCE_DIR <dir>
#         ->   <dir>/CSV, <dir>/FileSystem, <dir>/Images
# The destination is left as plain files (no .git anywhere in it).
#
# HOW THE DOWNLOAD IS CACHED (the point of this rewrite):
#   Instead of deleting and re-cloning the repository on every configure (which
#   re-downloads every blob and re-copies every file), the module keeps ONE
#   persistent SHALLOW clone (`--depth 1`: a single commit, no history) in a SHARED
#   cache directory OUTSIDE the build tree and outside the destination. Every build
#   variation of a project shares that clone, and all projects pointed at the same
#   cache share it too. On each configure:
#
#     1. `git ls-remote` reports the current tip (the only always-on network
#        call; it just lists refs and downloads nothing).
#     2. If that tip is the commit we last materialised for this destination and
#        the content is present, we are up to date: no download, no copy, done.
#     3. Otherwise we `git fetch --depth 1` the ref (just that one commit and its
#        objects come down the wire -- no history), then materialise the requested
#        paths at the new tip from the local object store.
#
#   Why shallow (and not a partial `--filter=blob:none` clone): a partial clone
#   keeps every commit but fetches each file's blob ON DEMAND -- one round-trip per
#   blob -- which is very slow on a high-latency link. A `--depth 1` clone fetches
#   exactly the commit we materialise (all of its blobs in one pack, no history),
#   which is both less data and far fewer round-trips. We never need the history,
#   so a shallow clone is strictly enough.
#
#   Net effect: a re-configure with no upstream change is a fast no-op; a
#   re-configure after a change fetches one commit and re-materialises only the
#   requested paths.
#
# Where the cache lives:
#   Default:   <source tree>/.fetch-sparse-cache/<name>/
#                  <source tree>/.fetch-sparse-cache/<name>/clone/   <- the git repo
#   Override:  -DFETCHCONTENT_SPARSE_CACHE_DIR=<dir>    (all sparse deps, shared)
#   <name> is the first argument to FetchContent_Sparse_Declare (the FetchContent
#   dependency key; the same role as FetchContent_Declare's first argument).
#
# Concurrent configures (e.g. two build trees of the same project) that share the
# cache are serialised with a lock file around the shared clone + copy, so parallel
# CMake invocations do not drive git against the same clone at once. The lock is
# acquired with an atomic create (no PID, no helper process) and a concurrent
# configure polls for it for a bounded 60 s. A lock whose mtime is older than a
# ceiling (default 300 s = 5 min; -DFETCHCONTENT_SPARSE_LOCK_STALE_SEC=<sec>) is
# treated as abandoned by a dead/hung configure and reclaimed. The holder also
# refreshes the lock's mtime (a "heartbeat") after each git step, so a multi-step
# hold is judged against its last progress, not its start.
#
# Revision (GIT_TAG) and auto-tracking:
#   * branch (e.g. master) -> tracked: `git ls-remote` reports the current tip;
#                              if it moved since the last fetch, the content is
#                              updated. (Mirrors FetchContent's "online" update.)
#   * tag      (e.g. v1.2)  -> tracked the same way (re-fetch if the tag moved).
#   * SHA      (40-hex)     -> pinned/immutable: never tracked, never re-polled.
#
# Offline / disconnected (mirrors FetchContent's own cache vars, global or per-name,
# e.g. FETCHCONTENT_FULLY_DISCONNECTED_MYFIXTURES):
#   * FETCHCONTENT_UPDATES_DISCONNECTED  -> skip the "has it moved?" check; use
#                                          cached content if present (else fetch once).
#   * FETCHCONTENT_FULLY_DISCONNECTED   -> no network at all; cached content is
#                                          required (fatal if absent).
#
# Manual refresh (force a re-fetch even if the ref looks unchanged):
#   -DFETCHCONTENT_SPARSE_REFRESH=ON                 (every sparse dep)
#   -DFETCHCONTENT_SPARSE_REFRESH=myfixtures          (just that one)
#
# Re-fetch semantics (SYNC, not mirror): an update UPDATES the destination -- fetched
# files are added and any whose content changed are overwritten, while local files
# that are not part of the fetch (e.g. test outputs saved into the tree) are left
# alone and upstream deletions do not propagate. To force a full mirror (clear the
# destination first) pass -DFETCHCONTENT_SPARSE_CLEAR=ON (every sparse dep) or
# -DFETCHCONTENT_SPARSE_CLEAR=<name> (just that one). The clear is guarded: it will
# never remove the source root or anything above it.
#
# BOTH REFRESH and CLEAR are ONE-SHOT: once read they are consumed (removed from the
# CMake cache) so a stale flag cannot keep wiping local files (CLEAR) or force
# re-fetches (REFRESH) on later, plain re-configures. Re-pass the -D flag if needed.

include_guard(GLOBAL)

include(FetchContent)   # Idempotent; provides FetchContent_SetPopulated().


# Run a git command (passed as a ;-list in `commandList`) and fail the configure
# step with useful diagnostics if it returns a non-zero exit code.
function(FetchContent_Sparse_RunGit step)
    # The command to run is everything after the step name (ARGN).
    execute_process(
        COMMAND ${ARGN}
        RESULT_VARIABLE   result
        OUTPUT_VARIABLE   out
        ERROR_VARIABLE    err
    )

    if(NOT result EQUAL 0)
        string(REPLACE ";" " " commandText "${ARGN}")
        message(STATUS "FetchContent_Sparse: git step '${step}' failed (code ${result}).")
        message(STATUS "  command: ${commandText}")
        if(out)
            string(STRIP "${out}" out)
            message(STATUS "  stdout: ${out}")
        endif()
        if(err)
            string(STRIP "${err}" err)
            message(STATUS "  stderr: ${err}")
        endif()
        message(FATAL_ERROR "FetchContent_Sparse: git step '${step}' failed (exit code ${result}).")
    endif()
endfunction()

# --- Safety: never allow a deletion to hit a source tree --------------------
# True when `child` is `base` itself or lives anywhere inside `base`
# (path-component aware, so "foo" does not match "foobar").
function(FetchContent_Sparse_IsInside child base outVar)
    get_filename_component(child "${child}" ABSOLUTE)
    get_filename_component(base  "${base}"  ABSOLUTE)
    if(child STREQUAL base)
        set(${outVar} TRUE PARENT_SCOPE)
        return()
    endif()
    string(LENGTH    "${base}"  baseLen)
    string(SUBSTRING "${child}" 0 ${baseLen} childPrefix)
    if(childPrefix STREQUAL base)
        string(LENGTH    "${child}" childLen)
        if(NOT childLen EQUAL baseLen)
            string(SUBSTRING "${child}" ${baseLen} 1 nextChar)
            if(nextChar STREQUAL "/" OR nextChar STREQUAL "\\")
                set(${outVar} TRUE PARENT_SCOPE)
                return()
            endif()
        endif()
    endif()
    set(${outVar} FALSE PARENT_SCOPE)
endfunction()

# Delete `dir` only if it is not a source tree and not an ancestor of one.
# We only ever intend to remove our own cache (a directory inside the source tree),
# so this is a hard guard against ever wiping the project by mistake.
function(FetchContent_Sparse_SafeRemove dir)
    get_filename_component(dir "${dir}" ABSOLUTE)
    foreach(protected IN ITEMS ${CMAKE_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
        if(protected STREQUAL "")
            continue()
        endif()
        get_filename_component(protected "${protected}" ABSOLUTE)
        if(dir STREQUAL protected)
            message(FATAL_ERROR
                "FetchContent_Sparse: refusing to remove '${dir}' (it is a source directory).")
        endif()
        FetchContent_Sparse_IsInside("${protected}" "${dir}" _inside)
        if(_inside)
            message(FATAL_ERROR
                "FetchContent_Sparse: refusing to remove '${dir}' (it contains source directory '${protected}').")
        endif()
    endforeach()
    file(REMOVE_RECURSE "${dir}")
endfunction()

# --- Option / revision helpers ----------------------------------------------

# Resolve a FetchContent-style boolean option, honouring both the global and the
# per-name form (e.g. FETCHCONTENT_UPDATES_DISCONNECTED and
# FETCHCONTENT_UPDATES_DISCONNECTED_<NAME>). Emits the value, or OFF.
function(FetchContent_Sparse_GetOpt name opt outVar)
    string(TOUPPER "${name}" _ucName)
    if(DEFINED "FETCHCONTENT_${opt}_${_ucName}")
        set(${outVar} "FETCHCONTENT_${opt}_${_ucName}" PARENT_SCOPE)
    elseif(DEFINED "FETCHCONTENT_${opt}")
        set(${outVar} "FETCHCONTENT_${opt}" PARENT_SCOPE)
    else()
        set(${outVar} "OFF" PARENT_SCOPE)
    endif()
endfunction()

# True when `rev` looks like a commit hash (7-64 hex chars: SHA-1 is 40,
# SHA-256 is 64). Such a revision is treated as fixed (it cannot move), so it is
# never tracked or re-polled. CMake's regex engine lacks the {n,m} interval
# quantifier, so the length is checked with string(LENGTH).
function(FetchContent_Sparse_IsHash rev outVar)
    set(${outVar} FALSE PARENT_SCOPE)
    if("${rev}" MATCHES "^[0-9a-fA-F]+$")
        string(LENGTH "${rev}" _len)
        if(_len GREATER_EQUAL 7 AND _len LESS_EQUAL 64)
            set(${outVar} TRUE PARENT_SCOPE)
        endif()
    endif()
endfunction()

# Resolve the current tip commit of `ref` in `repo` via `git ls-remote`. Emits the
# SHA, or an empty string if the remote is unreachable (offline) or the ref is not
# found. This is the module's only always-on "am I up to date?" network call.
function(FetchContent_Sparse_ResolveTip gitExe repo ref outVar)
    execute_process(
        COMMAND "${gitExe}" ls-remote "${repo}" "${ref}"
        RESULT_VARIABLE _lr
        OUTPUT_VARIABLE _lo
        ERROR_VARIABLE  _le
    )
    set(_match "")
    if(_lr EQUAL 0 AND _lo MATCHES "^([0-9a-fA-F]+)")
        set(_match "${CMAKE_MATCH_1}")
    endif()
    string(LENGTH "${_match}" _len)
    if(_len GREATER_EQUAL 7)
        set(${outVar} "${_match}" PARENT_SCOPE)
    else()
        set(${outVar} "" PARENT_SCOPE)
    endif()
endfunction()

# Read the stamp for a destination and, if it was written for the same repo/ref/
# paths as now, emit the commit it records (otherwise an empty string). The stamp
# is the per-destination "I was materialised at commit X" record; it is what makes
# a re-configure with no upstream change a fast no-op.
function(FetchContent_Sparse_ReadStamp stampFile repo ref paths outSha)
    set(${outSha} "" PARENT_SCOPE)
    if(NOT EXISTS "${stampFile}")
        return()
    endif()
    file(READ "${stampFile}" _oldStamp)
    string(REPLACE "|" ";" _parts "${_oldStamp}")
    list(LENGTH _parts _n)
    if(_n EQUAL 4)
        list(GET _parts 0 _r)
        list(GET _parts 1 _ref)
        list(GET _parts 2 _sha)
        list(GET _parts 3 _p)
        if(_r STREQUAL "${repo}" AND _ref STREQUAL "${ref}" AND _p STREQUAL "${paths}" AND _sha)
            set(${outSha} "${_sha}" PARENT_SCOPE)
        endif()
    endif()
endfunction()

# Convert git's newline-separated output into a CMake (semicolon) list, dropping
# blank lines and any CRLF so the entries are clean paths.
function(FetchContent_Sparse_ParseLines text outVar)
    string(REPLACE "\r" "" text "${text}")
    string(REPLACE "\n" ";" _list "${text}")
    set(_clean "")
    foreach(item IN LISTS _list)
        string(STRIP "${item}" _s)
        if(_s)
            list(APPEND _clean "${_s}")
        endif()
    endforeach()
    set(${outVar} "${_clean}" PARENT_SCOPE)
endfunction()

# List the files that changed between `lastSha` and `curTip` under the given
# pathspecs, each reported by its CURRENT (new) name. Added, modified and type-
# changed files are listed; renamed/copied entries use the destination (last)
# field; deleted files are omitted so upstream deletions do not propagate.
# `outOk` is TRUE only if the diff was computed successfully -- an empty list with
# outOk TRUE means "nothing changed", whereas outOk FALSE means "try a full copy".
function(FetchContent_Sparse_ChangedFiles gitExe cloneDir lastSha curTip pathsList outVar outOk)
    set(${outVar} "" PARENT_SCOPE)
    set(${outOk} FALSE PARENT_SCOPE)
    execute_process(
        COMMAND "${gitExe}" -C "${cloneDir}" diff --name-status "${lastSha}" "${curTip}" -- ${pathsList}
        RESULT_VARIABLE  _r
        OUTPUT_VARIABLE  _o
    )
    if(NOT _r EQUAL 0)
        return()
    endif()
    FetchContent_Sparse_ParseLines("${_o}" _lines)
    set(_out "")
    foreach(line IN LISTS _lines)
        string(REPLACE "\t" ";" _parts "${line}")
        list(LENGTH _parts _n)
        if(_n LESS 2)
            continue()
        endif()
        list(GET _parts 0 _status)
        string(SUBSTRING "${_status}" 0 1 _kind)
        if(_kind STREQUAL "D")
            continue()
        endif()
        if(_kind STREQUAL "R" OR _kind STREQUAL "C")
            math(EXPR _lastIdx "${_n} - 1")
            list(GET _parts ${_lastIdx} _path)
        else()
            list(GET _parts 1 _path)
        endif()
        if(_path)
            list(APPEND _out "${_path}")
        endif()
    endforeach()
    set(${outVar} "${_out}" PARENT_SCOPE)
    set(${outOk} TRUE PARENT_SCOPE)
endfunction()

# --- Concurrency lock -------------------------------------------------------
# Acquire an exclusive, cross-platform lock (bounded wait) so that parallel CMake
# configures that share a cache do not drive git against the same clone at once.
# `staleSec` is the reclaim ceiling (a lock whose mtime is older than this is
# assumed abandoned and taken over); the wait below is a fixed 60 s. Emits TRUE
# when the lock is held, FALSE when it could not be obtained. The lock is created
# atomically (PowerShell FileMode::CreateNew on Windows; the shell noclobber
# `set -C` on Unix) -- no PID, no helper process -- so it is portable. A lock left
# behind by a configure that was cancelled, killed, or hit a fatal error before
# releasing would otherwise block every later configure, hence the ceiling.
function(FetchContent_Sparse_AcquireLock lockFile staleSec outHeld)
    set(${outHeld} FALSE PARENT_SCOPE)

    # Bounded wait: how long a concurrent configure polls for the lock to free up
    # before giving up (the caller then fails the configure with a clear message).
    set(_waitSec 60)

    if(WIN32)
        # ONE string, not a CMake list: quoting a list as "${_script}" would join
        # the fragments with ';' and a stray ';' between '}' and 'catch' makes
        # PowerShell reject the try/catch. ($-prefixed lowercase are literal in
        # CMake; only ${lockFile}, ${staleSec} and ${_waitSec} are expanded.)
        # Reclaim: if the lock's mtime is older than staleSec, delete it and retry.
        set(_script
            "$l='${lockFile}';$st=[TimeSpan]::FromSeconds(${staleSec});$d=(Get-Date).AddSeconds(${_waitSec});while($true){try{$h=[System.IO.File]::Open($l,'CreateNew');$h.Close();break}catch{try{if(((Get-Date)-(Get-Item -LiteralPath $l -ErrorAction Stop).LastWriteTime) -gt $st){Remove-Item -LiteralPath $l -Force}}catch{};if((Get-Date) -gt $d){exit 1};Start-Sleep -Milliseconds 250}}")
        execute_process(
            COMMAND powershell -NoProfile -ExecutionPolicy Bypass -Command "${_script}"
            RESULT_VARIABLE _r
        )
    else()
        # One-line sh script (single CMake string). `set -C` is the noclobber lock;
        # `find -mmin +${_staleMin}` reclaims a lock older than the ceiling. find
        # only takes whole minutes, so express staleSec in minutes (round up).
        math(EXPR _staleMin "(${staleSec} + 59) / 60")
        math(EXPR _waitIters "${_waitSec} * 4")   # 60 s at 0.25 s polls
        set(_script
            "l='${lockFile}'; i=0; while [ $i -lt ${_waitIters} ]; do if ( set -C; printf 'locked' > \"$l\" 2>/dev/null ); then exit 0; fi; if [ -n \"$(find \"$l\" -maxdepth 0 -mmin +${_staleMin} 2>/dev/null)\" ]; then rm -f \"$l\"; fi; i=$((i+1)); sleep 0.25; done; exit 1")
        execute_process(COMMAND /bin/sh -c "${_script}" RESULT_VARIABLE _r)
    endif()

    if(_r EQUAL 0)
        set(${outHeld} TRUE PARENT_SCOPE)
    endif()
endfunction()

# Release the lock (remove the lock file). Idempotent.
function(FetchContent_Sparse_ReleaseLock lockFile)
    file(REMOVE "${lockFile}")
endfunction()

# Refresh a HELD lock's "last touched" time so the stale ceiling is measured from
# the holder's last progress, not from when it first acquired the lock. This is
# the pure-CMake "heartbeat": it can only run at points CMake actually reaches
# (between git steps -- CMake is single-threaded and execute_process is blocking),
# so it keeps a multi-step holder's lock fresh even if the total hold would
# otherwise exceed the ceiling. Re-writing the file updates its mtime; we own the
# lock, so this is safe. (It cannot fire DURING the one long network fetch, which
# is exactly why the ceiling still exists.)
function(FetchContent_Sparse_TouchLock lockFile)
    file(WRITE "${lockFile}" "locked")
endfunction()

# Sparse-checkout capable FetchContent_Declare. See the header for usage.
function(FetchContent_Sparse_Declare contentName)
    cmake_parse_arguments(FC
        "QUIET"                                # flags
        "GIT_REPOSITORY;GIT_TAG;SOURCE_DIR"    # single-value keywords
        "GIT_SPARSE_CHECKOUT;SPARSE_PATHS"     # multi-value keywords
        ${ARGN}
    )

    # SPARSE_PATHS is a synonym for GIT_SPARSE_CHECKOUT. If both are given,
    # SPARSE_PATHS wins (treat it as the more recent / explicit choice).
    if(DEFINED FC_SPARSE_PATHS)
        set(FC_GIT_SPARSE_CHECKOUT ${FC_SPARSE_PATHS})
    endif()

    if(NOT FC_GIT_REPOSITORY)
        message(FATAL_ERROR "FetchContent_Sparse_Declare(${contentName}): GIT_REPOSITORY is required.")
    endif()
    # GIT_SPARSE_CHECKOUT (or its synonym SPARSE_PATHS) must be chosen
    # explicitly. An empty value is allowed and means "checkout the whole root";
    # omitting both is a bug, so fail loudly.
    if(NOT DEFINED FC_GIT_SPARSE_CHECKOUT)
        message(FATAL_ERROR "FetchContent_Sparse_Declare(${contentName}): GIT_SPARSE_CHECKOUT <path>... (or SPARSE_PATHS) is required; use an empty list for a whole-root checkout.")
    endif()
    if(NOT FC_GIT_TAG)
        set(FC_GIT_TAG "HEAD")   # default: the default branch's tip
    endif()

    find_package(Git REQUIRED)
    if(NOT GIT_EXECUTABLE)
        find_program(GIT_EXECUTABLE NAMES git)
    endif()
    if(NOT GIT_EXECUTABLE)
        # Last resort: rely on 'git' being on PATH (execute_process resolves it).
        set(GIT_EXECUTABLE "git")
    endif()

    # Where the kept content will land (plain files, no .git anywhere in it).
    if(NOT FC_SOURCE_DIR)
        if(NOT DEFINED FETCHCONTENT_BASE_DIR)
            set(FETCHCONTENT_BASE_DIR "${CMAKE_BINARY_DIR}/_deps")
        endif()
        set(FC_SOURCE_DIR "${FETCHCONTENT_BASE_DIR}/${contentName}-src")
    endif()
    get_filename_component(FC_SOURCE_DIR "${FC_SOURCE_DIR}" ABSOLUTE)

    # --- Shared cache layout (outside the build tree and the destination) -----
    # One subdirectory per dependency (<name>); inside it, the persistent clone
    # and a per-destination stamp. Overridable (and shareable) via a variable.
    if(DEFINED FETCHCONTENT_SPARSE_CACHE_DIR AND FETCHCONTENT_SPARSE_CACHE_DIR)
        set(_cacheRoot "${FETCHCONTENT_SPARSE_CACHE_DIR}")
    else()
        set(_cacheRoot "${CMAKE_SOURCE_DIR}/.fetch-sparse-cache")
    endif()
    get_filename_component(_cacheRoot "${_cacheRoot}" ABSOLUTE)

    set(nameDir   "${_cacheRoot}/${contentName}")
    set(cloneDir  "${nameDir}/clone")
    set(binaryDir "${CMAKE_BINARY_DIR}/_deps/${contentName}-build")

    # The stamp is keyed by the destination path, so two projects that share one
    # cache (and the same <name>) but write to different folders never clobber
    # each other's "I am at commit X" record.
    string(SHA1 _destHash "${FC_SOURCE_DIR}")
    string(SUBSTRING "${_destHash}" 0 12 _destHash)
    set(stampFile "${nameDir}/.stamp-${_destHash}")
    set(lockFile  "${nameDir}/.lock")

    # NB: pass the list UNQUOTED -- CMake 4.x's list(JOIN) no longer accepts a
    # quoted ;-list as its first argument (it silently produces an empty string).
    list(JOIN FC_GIT_SPARSE_CHECKOUT "," pathsJoined)

    # Is the requested revision a fixed commit hash? Branches/tags can move and are
    # auto-tracked; a hash cannot move and is never re-polled.
    FetchContent_Sparse_IsHash("${FC_GIT_TAG}" _isHash)

    file(GLOB _presentContent "${FC_SOURCE_DIR}/*")
    if(_presentContent)
        set(_contentPresent ON)
    else()
        set(_contentPresent OFF)
    endif()

    # --- Offline / disconnected switches (mirror FetchContent's own names) -----
    FetchContent_Sparse_GetOpt(${contentName} "UPDATES_DISCONNECTED" _updatesDisc)
    FetchContent_Sparse_GetOpt(${contentName} "FULLY_DISCONNECTED"   _fullyDisc)
    if(_updatesDisc AND ${_updatesDisc})
        set(_updatesDisc ON)
    else()
        set(_updatesDisc OFF)
    endif()
    if(_fullyDisc AND ${_fullyDisc})
        set(_fullyDisc ON)
    else()
        set(_fullyDisc OFF)
    endif()

    # --- Manual refresh / clear hatches (one-shot) -----------------------------
    set(_refresh OFF)
    if(DEFINED FETCHCONTENT_SPARSE_REFRESH AND NOT FETCHCONTENT_SPARSE_REFRESH STREQUAL "OFF")
        if(FETCHCONTENT_SPARSE_REFRESH MATCHES "^(ON|TRUE|YES|1)$"
           OR "${contentName}" IN_LIST FETCHCONTENT_SPARSE_REFRESH)
            set(_refresh ON)
        endif()
    endif()
    set(_clear OFF)
    if(DEFINED FETCHCONTENT_SPARSE_CLEAR AND NOT FETCHCONTENT_SPARSE_CLEAR STREQUAL "OFF")
        if(FETCHCONTENT_SPARSE_CLEAR MATCHES "^(ON|TRUE|YES|1)$"
           OR "${contentName}" IN_LIST FETCHCONTENT_SPARSE_CLEAR)
            set(_clear ON)
        endif()
    endif()
    # Consume the one-shot flags so a stale one cannot keep wiping local files
    # (CLEAR) or force re-fetches (REFRESH) on later, plain re-configures.
    unset(FETCHCONTENT_SPARSE_REFRESH CACHE)
    unset(FETCHCONTENT_SPARSE_CLEAR CACHE)

        # --- Disconnected fast-paths -----------------------------------------------
    if(_fullyDisc OR _updatesDisc)
        if(_contentPresent)
            message(STATUS "FetchContent_Sparse(${contentName}): disconnected; using cached content at ${FC_SOURCE_DIR}.")
            FetchContent_SetPopulated(${contentName} SOURCE_DIR "${FC_SOURCE_DIR}" BINARY_DIR "${binaryDir}")
            return()
        endif()
        if(_fullyDisc)
            message(FATAL_ERROR "FetchContent_Sparse(${contentName}): FETCHCONTENT_FULLY_DISCONNECTED is set but there is no cached content at ${FC_SOURCE_DIR}.")
        endif()
        set(_track OFF)     # updates disconnected: download once, no "moved?" check
    else()
        set(_track ON)
    endif()

    # --- Resolve the current tip (online, unless tracking is disabled) ---------
    # For a fixed hash this is the hash itself (no network). For a branch/tag it is
    # `git ls-remote` -- the only network call used to decide whether to update.
    # An unreachable remote (offline) degrades gracefully: use the cached content
    # if we have some, otherwise fail with a clear message.
    set(_curTip "")
    if(_track)
        if(_isHash)
            string(TOLOWER "${FC_GIT_TAG}" _curTip)
        else()
            FetchContent_Sparse_ResolveTip("${GIT_EXECUTABLE}" "${FC_GIT_REPOSITORY}" "${FC_GIT_TAG}" _curTip)
            if(NOT _curTip)
                if(_contentPresent)
                    message(STATUS "FetchContent_Sparse(${contentName}): cannot reach ${FC_GIT_REPOSITORY} (offline); using cached content at ${FC_SOURCE_DIR}.")
                    FetchContent_SetPopulated(${contentName} SOURCE_DIR "${FC_SOURCE_DIR}" BINARY_DIR "${binaryDir}")
                    return()
                endif()
                message(FATAL_ERROR "FetchContent_Sparse(${contentName}): cannot reach ${FC_GIT_REPOSITORY} to resolve '${FC_GIT_TAG}', and there is no cached content at ${FC_SOURCE_DIR}.")
            endif()
        endif()
    endif()

    # --- Up-to-date fast path (the common re-configure) ------------------------
    # If this destination was already materialised at the current tip, the content
    # is present, and we are not forcing a refresh, there is nothing to download
    # or copy. This is a single `git ls-remote` + a stamp read -- no clone, no copy.
    set(_upToDate OFF)
    if(NOT _refresh AND NOT _clear AND _contentPresent)
        FetchContent_Sparse_ReadStamp("${stampFile}" "${FC_GIT_REPOSITORY}" "${FC_GIT_TAG}" "${pathsJoined}" _lastSha)
        if(_lastSha)
            if(_isHash)
                # User's hash (full or short) must prefix the stored full commit.
                if(_lastSha MATCHES "^${FC_GIT_TAG}")
                    set(_upToDate ON)
                endif()
            elseif(_lastSha STREQUAL "${_curTip}")
                set(_upToDate ON)
            endif()
        endif()
    endif()
    if(_upToDate)
        message(STATUS "FetchContent_Sparse(${contentName}): up to date at ${_curTip}; nothing to do.")
        FetchContent_SetPopulated(${contentName} SOURCE_DIR "${FC_SOURCE_DIR}" BINARY_DIR "${binaryDir}")
        return()
    endif()

        # --- Update (shared clone + destination), serialised by the lock -----------
    # Stale-lock ceiling (seconds): a lock untouched for longer than this is treated
    # as left behind by a dead/hung configure and reclaimed. It must exceed the
    # worst-case single `git fetch`/`clone`, or a legitimately slow download could
    # be stolen by a concurrent configure. Default 300 s (5 min); override with
    # -DFETCHCONTENT_SPARSE_LOCK_STALE_SEC=<sec>. (The bounded wait is fixed at 60 s.)
    set(_lockStaleSec 300)
    if(DEFINED FETCHCONTENT_SPARSE_LOCK_STALE_SEC AND FETCHCONTENT_SPARSE_LOCK_STALE_SEC)
        set(_lockStaleSec "${FETCHCONTENT_SPARSE_LOCK_STALE_SEC}")
    endif()
    if(NOT _lockStaleSec MATCHES "^[0-9]+$" OR _lockStaleSec LESS 1)
        set(_lockStaleSec 300)
    endif()

    file(MAKE_DIRECTORY "${nameDir}")
    FetchContent_Sparse_AcquireLock("${lockFile}" "${_lockStaleSec}" _lockHeld)
    if(NOT _lockHeld)
        message(FATAL_ERROR "FetchContent_Sparse(${contentName}): could not acquire the shared-clone lock '${lockFile}' within 60 s. A lock untouched for more than ${_lockStaleSec}s (FETCHCONTENT_SPARSE_LOCK_STALE_SEC) is reclaimed automatically; a fresher one is still held by a concurrent configure -- wait for it to finish, or if none is running, delete that file and retry.")
    endif()

    # A sibling configure may have already brought this destination up to date
    # while we waited for the lock; re-check before doing any work. (Skipped when
    # we are forcing a refresh or a clear -- those must always re-materialise.)
    if(NOT _refresh AND NOT _clear)
        file(GLOB _presentNow "${FC_SOURCE_DIR}/*")
        FetchContent_Sparse_ReadStamp("${stampFile}" "${FC_GIT_REPOSITORY}" "${FC_GIT_TAG}" "${pathsJoined}" _reLast)
        if(_presentNow AND _reLast)
            if(_isHash)
                if(_reLast MATCHES "^${FC_GIT_TAG}")
                    FetchContent_Sparse_ReleaseLock("${lockFile}")
                    FetchContent_SetPopulated(${contentName} SOURCE_DIR "${FC_SOURCE_DIR}" BINARY_DIR "${binaryDir}")
                    return()
                endif()
            elseif(_reLast STREQUAL "${_curTip}")
                FetchContent_Sparse_ReleaseLock("${lockFile}")
                FetchContent_SetPopulated(${contentName} SOURCE_DIR "${FC_SOURCE_DIR}" BINARY_DIR "${binaryDir}")
                return()
            endif()
        endif()
    endif()

    # --- Ensure the persistent clone exists and belongs to this repo -----------
    # A valid clone has an origin URL matching the requested repository and is NOT a
    # `--filter=blob:none` partial clone (a partial clone sets `promisor = true` for
    # its origin; a shallow or full clone does not). A clone left behind by an older
    # revision of this module was such a partial clone; the check below rejects it so
    # it is re-created as a `--depth 1` SHALLOW clone and the faster download path is
    # actually used. (A plain full clone is accepted too -- it is simply shallow-
    # fetched on first use, which is fine.) This is the ONLY place a clone is created
    # or removed.
    set(_cloneValid FALSE)
    if(EXISTS "${cloneDir}/.git")
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${cloneDir}" remote get-url origin
            RESULT_VARIABLE _oR OUTPUT_VARIABLE _oO ERROR_QUIET)
        if(_oR EQUAL 0)
            string(STRIP "${_oO}" _oO)
            if(_oO STREQUAL "${FC_GIT_REPOSITORY}")
                execute_process(
                    COMMAND "${GIT_EXECUTABLE}" -C "${cloneDir}" config --get remote.origin.promisor
                    RESULT_VARIABLE _pR OUTPUT_VARIABLE _pO ERROR_QUIET)
                string(STRIP "${_pO}" _pO)
                if(NOT _pO STREQUAL "true")
                    set(_cloneValid TRUE)
                endif()
            endif()
        endif()
    endif()
    if(NOT _cloneValid)
        if(EXISTS "${cloneDir}")
            FetchContent_Sparse_SafeRemove("${cloneDir}")
        endif()
        message(STATUS "FetchContent_Sparse(${contentName}): creating shared clone at ${cloneDir}")
        # A `--depth 1` SHALLOW clone: the tip commit + its full object set, with no
        # history. (A partial `--filter=blob:none` clone would fetch each blob on
        # demand -- one round-trip per file -- which is very slow on a high-latency
        # link; a shallow clone fetches exactly the commit we need in a single pack.)
        FetchContent_Sparse_RunGit("clone" "${GIT_EXECUTABLE}" clone --no-checkout --depth 1 "${FC_GIT_REPOSITORY}" "${cloneDir}")
        FetchContent_Sparse_TouchLock("${lockFile}")   # heartbeat: progress made
    endif()

    # --- Bring the clone up to the requested revision ---------------------------
    if(NOT _isHash)
        # Tracked branch/tag: shallow-fetch its current tip (just that one commit and
        # its objects come down the wire -- no history).
        FetchContent_Sparse_RunGit("fetch" "${GIT_EXECUTABLE}" -C "${cloneDir}" fetch --depth 1 origin "${FC_GIT_TAG}")
    else()
        # A pinned SHA: shallow-fetch it best-effort (works when the SHA is reachable
        # and the server allows a shallow-by-SHA request); if that is rejected, fall
        # back to a plain fetch; the commit must otherwise already be present in the
        # shared clone.
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${cloneDir}" fetch --depth 1 origin "${FC_GIT_TAG}"
            RESULT_VARIABLE _fh1 OUTPUT_QUIET ERROR_QUIET)
        if(NOT _fh1 EQUAL 0)
            execute_process(
                COMMAND "${GIT_EXECUTABLE}" -C "${cloneDir}" fetch origin "${FC_GIT_TAG}"
                RESULT_VARIABLE _fh2 OUTPUT_QUIET ERROR_QUIET)
            if(NOT _fh2 EQUAL 0)
                message(STATUS "FetchContent_Sparse(${contentName}): could not fetch SHA '${FC_GIT_TAG}' from ${FC_GIT_REPOSITORY}; using it if already present in the shared clone.")
            endif()
        endif()
    endif()
    FetchContent_Sparse_TouchLock("${lockFile}")   # heartbeat: progress made

    # Keep the object store tidy by consolidating any accumulated packs. `git gc
    # --auto` is a no-op when the clone is already healthy, so this is cheap on the
    # normal path.
    FetchContent_Sparse_RunGit("gc" "${GIT_EXECUTABLE}" -C "${cloneDir}" gc --auto)
    FetchContent_Sparse_TouchLock("${lockFile}")   # heartbeat: progress made

    # Resolve the full commit for the diff, the copy and the stamp. For a tracked
    # branch/tag this is exactly what we just fetched (FETCH_HEAD); for a pinned
    # SHA it is the SHA itself. (After a `fetch origin <branch>` the local branch is
    # not auto-updated, so FETCH_HEAD -- not the branch name -- is authoritative.)
    if(NOT _isHash)
        set(_resolveRef "FETCH_HEAD")
    else()
        set(_resolveRef "${FC_GIT_TAG}")
    endif()
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${cloneDir}" rev-parse "${_resolveRef}^{commit}"
        RESULT_VARIABLE _rpR OUTPUT_VARIABLE _rpO)
    if(NOT _rpR EQUAL 0)
        FetchContent_Sparse_ReleaseLock("${lockFile}")
        message(FATAL_ERROR "FetchContent_Sparse(${contentName}): '${FC_GIT_TAG}' could not be resolved to a commit in ${cloneDir}.")
    endif()
    string(STRIP "${_rpO}" _fullSha)

    # --- Extract the requested content at <_fullSha> into the destination ------
    # Fresh (no usable stamp) or forced CLEAR -> extract every requested path.
    # Otherwise, if we know the commit this destination was last materialised at,
    # extract only the files that changed since then (a SYNC: adds/updates files,
    # never deletes them, so local extras in the tree are preserved).
    if(_clear)
        FetchContent_Sparse_SafeRemove("${FC_SOURCE_DIR}")
    endif()
    file(MAKE_DIRECTORY "${FC_SOURCE_DIR}")

    set(_skipCopy OFF)
    set(_toArchive "${FC_GIT_SPARSE_CHECKOUT}")
    if(NOT _clear AND NOT _refresh AND _lastSha)
        # Only trust an incremental copy if the stored commit is still present in
        # the shared clone; otherwise fall back to a full extract.
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" -C "${cloneDir}" cat-file -e "${_lastSha}^{commit}"
            RESULT_VARIABLE _cfR ERROR_QUIET)
        if(_cfR EQUAL 0)
            FetchContent_Sparse_ChangedFiles(
                "${GIT_EXECUTABLE}" "${cloneDir}" "${_lastSha}" "${_fullSha}"
                "${FC_GIT_SPARSE_CHECKOUT}" _changed _changedOk)
            if(_changedOk)
                if(_changed)
                    set(_toArchive "${_changed}")   # incremental: only the changed files
                else()
                    set(_skipCopy ON)               # nothing changed: content is already correct
                endif()
            endif()
        endif()
    endif()

    if(_skipCopy)
        message(STATUS "FetchContent_Sparse(${contentName}): no changes ${_lastSha}..${_fullSha}; content already up to date.")
    else()
        # Materialise <_fullSha> for exactly the paths in _toArchive, preserving the
        # repository's directory structure under the destination, and WITHOUT a .git
        # in the destination. We do this with git's own working-tree writer, pointed
        # straight at the destination via --work-tree:
        #
        #     git -C <clone> --work-tree=<dest> checkout <sha> -- ':(top)<path>'...
        #
        # This is deliberately NOT the previous `git archive` + `tar -x`: on Windows
        # the system tar (bsdtar/libarchive) corrupts non-ASCII filenames when
        # extracting to disk, so a fixture whose name contains a non-ASCII character
        # (e.g. a 'c-cedilla', U+00E7) would land under a mangled name -- possibly
        # even with embedded NULs -- and any /utf-8 consumer that opens the
        # correctly-named file would then fail to find it. Git writes filenames
        # through the platform's wide-character APIs, so UTF-8 names are preserved
        # on Windows, macOS and Unix alike. The shallow clone already holds every
        # blob of the target commit locally, and the destination keeps no .git (it
        # stays in the shared clone).
        #
        # Every pathspec is prefixed with the git pathspec prefix ":(top)" so it is
        # matched relative to the TOP of the repository, independent of the process
        # CWD. The prefix is REQUIRED here: --work-tree=<dest> points at a directory
        # that is itself the work-tree of a DIFFERENT repository (e.g. tacentview,
        # whose SOURCE_DIR is the tacentview source tree, which already has its own
        # .git). Against such a foreign work-tree a bare relative pathspec such as
        # 'Images' is resolved against the CWD and does not match -- git then fails
        # with "pathspec 'Images' did not match any file(s) known to git". Anchoring
        # each pathspec to the repo top with ":(top)" makes the checkout CWD-independent.
        set(_specList "")
        foreach(_specPath IN LISTS _toArchive)
            list(APPEND _specList ":(top)${_specPath}")
        endforeach()
        # NB: ${_specList} is passed UNQUOTED on purpose. It holds a CMake ;-list of
        # ":(top)-anchored" pathspecs; left unquoted, CMake expands it into one argv
        # element per pathspec. Quoting it would pass the whole list as one mangled
        # argument (and an empty list yields a plain whole-root checkout, as before).
        #
        # -c core.autocrlf=false tells git to write the stored bytes verbatim (no
        # CRLF<->LF translation) for THIS checkout. It is load-bearing: the fixtures
        # must be byte-exact. On a host where core.autocrlf resolves to true/system
        # (e.g. a Windows CI runner), git would otherwise rewrite any NUL-free "text"
        # file to CRLF when materialising into a foreign --work-tree whose own tree
        # does not supply a `* -text` gitattribute -- corrupting e.g. UTF8.txt
        # (323->327 bytes) while the NUL-bearing UTF16/32 files pass untouched. That
        # is why only the UTF-8 identity check fails on Windows. The `* -text`
        # attribute lives in the SOURCE repo, but a --work-tree checkout consults the
        # DESTINATION tree for attributes, so we disable translation on the command
        # line rather than relying on the source repo's .gitattributes.
        FetchContent_Sparse_RunGit(
            "checkout" "${GIT_EXECUTABLE}" -C "${cloneDir}" -c core.autocrlf=false --work-tree=${FC_SOURCE_DIR} checkout "${_fullSha}" -- ${_specList})
        FetchContent_Sparse_TouchLock("${lockFile}")   # heartbeat: progress made
        message(STATUS "FetchContent_Sparse(${contentName}): materialised ${_fullSha} -> ${FC_SOURCE_DIR}")
    endif()

    # --- Record what we just materialised (per-destination stamp) --------------
    set(_stamp "${FC_GIT_REPOSITORY}|${FC_GIT_TAG}|${_fullSha}|${pathsJoined}")
    file(WRITE "${stampFile}" "${_stamp}")

    # Hand the result back to the standard FetchContent machinery.
    FetchContent_SetPopulated(${contentName} SOURCE_DIR "${FC_SOURCE_DIR}" BINARY_DIR "${binaryDir}")

    # Release the lock (the content and stamp are now in a consistent state).
    FetchContent_Sparse_ReleaseLock("${lockFile}")
endfunction()







