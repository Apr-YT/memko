@echo off
rem run_tests.bat - local unit tests (version family + wire protocol + ELF symbols + search + watch)
rem NOTE: ASCII-only on purpose. cmd parses .bat in the ANSI codepage (GBK here);
rem       UTF-8 Chinese comments would swallow the ^ line-continuations and break the script.
rem Inner loop (seconds, no C compile): scripts\check_fast.ps1 runs every python guardrail
rem   listed at the bottom of this file; add -FixDocs to auto-align PROJECT_MAP numbers.
rem One test only: scripts\run_one_test.ps1 test_search  (builds with the exact gcc line
rem   parsed out of this file, so flags never drift; -Diagnose rebuilds -g -O0 + gdb bt).
rem This script stays the authority: a green check_fast is a pre-check, not a regression.
setlocal
set "ROOT=%~dp0..\.."
if not exist "%ROOT%\build\pc" mkdir "%ROOT%\build\pc"

gcc -O2 -Wall -I"%ROOT%" -o "%ROOT%\build\pc\test_version.exe" ^
  "%ROOT%\tests\unit\test_version.c" "%ROOT%\agentd\ko_version.c"
if errorlevel 1 ( echo [FAIL] test_version build & exit /b 1 )

g++ -std=c++17 -O2 -Wall -I"%ROOT%\third_party" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_wire.exe" "%ROOT%\tests\unit\test_wire.cpp"
if errorlevel 1 ( echo [FAIL] test_wire build & exit /b 1 )

rem comm-layer failure semantics: real sockets, fake peer on 127.0.0.1 drives
rem AgentClient::call() -> no response / half frame / bad magic / bad version.
g++ -std=c++17 -O2 -Wall -I"%ROOT%" -I"%ROOT%\third_party" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_wire_io.exe" "%ROOT%\tests\unit\test_wire_io.cpp" ^
  "%ROOT%\server\device\agent_client.cpp" -lws2_32
if errorlevel 1 ( echo [FAIL] test_wire_io build & exit /b 1 )

rem malformed-response guard (audit probes C1-C6): real sockets drive
rem AgentClient::call() against a fake peer - oversize/truncated payload, bad
rem version, seq-ok but cmd-mismatch, 200 stray-seq frames, event flood.
rem The cmd-mismatch case pins "same seq + wrong cmd must be a protocol error";
rem the old seq-only check silently returned another command's payload.
g++ -std=c++17 -O2 -Wall -I"%ROOT%" -I"%ROOT%\third_party" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_wire_malformed.exe" "%ROOT%\tests\unit\test_wire_malformed.cpp" ^
  "%ROOT%\server\device\agent_client.cpp" -lws2_32
if errorlevel 1 ( echo [FAIL] test_wire_malformed build & exit /b 1 )

rem session enum guardrail: put_type / put_region / put_op reject explicit bad
rem values (false, no default written) while missing fields still default.
g++ -std=c++17 -O2 -Wall -I"%ROOT%" -I"%ROOT%\third_party" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_session.exe" "%ROOT%\tests\unit\test_session.cpp" ^
  "%ROOT%\server\session.cpp" "%ROOT%\server\annotations.cpp" ^
  "%ROOT%\server\device\agent_client.cpp" -lws2_32
if errorlevel 1 ( echo [FAIL] test_session build & exit /b 1 )

rem PC-side tool parameter mapping, end to end: local fake agentd on 127.0.0.1,
rem real Session::call_tool -> real AgentClient -> fake peer; asserts the params
rem that actually go on the wire (addr normalization, enum ints, aligned 0/1,
rem absent-option must not be sent). This is the only layer that would catch
rem "schema declares it, agentd implements it, session.cpp never forwards it".
g++ -std=c++17 -O2 -Wall -I"%ROOT%" -I"%ROOT%\third_party" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_tool_payloads.exe" "%ROOT%\tests\unit\test_tool_payloads.cpp" ^
  "%ROOT%\server\session.cpp" "%ROOT%\server\annotations.cpp" ^
  "%ROOT%\server\device\agent_client.cpp" -lws2_32
if errorlevel 1 ( echo [FAIL] test_tool_payloads build & exit /b 1 )
echo === test_tool_payloads ===
"%ROOT%\build\pc\test_tool_payloads.exe"
if errorlevel 1 ( echo [FAIL] test_tool_payloads & exit /b 1 )

rem HTTP exposure surface: host_is_loopback / origin_allowed. A string compare against
rem "0.0.0.0" missed :: / [::] / LAN addresses (silent unauthenticated exposure), and a
rem bare prefix check let http://127.0.0.1.evil.com through.
g++ -std=c++17 -O2 -Wall -I"%ROOT%" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_net_guard.exe" "%ROOT%\tests\unit\test_net_guard.cpp" -lws2_32
if errorlevel 1 ( echo [FAIL] test_net_guard build & exit /b 1 )
echo === test_net_guard ===
"%ROOT%\build\pc\test_net_guard.exe"
if errorlevel 1 ( echo [FAIL] test_net_guard & exit /b 1 )



rem MCP/JSON-RPC layer: single message, batch (JSON-RPC 2.0 array), batch with
rem notifications, empty batch, junk element inside a batch. A batch used to be
rem rejected wholesale with id:null, which broke clients that merge concurrent
rem tools/call into one frame.
g++ -std=c++17 -O2 -Wall -I"%ROOT%" -I"%ROOT%\third_party" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_protocol.exe" "%ROOT%\tests\unit\test_protocol.cpp" ^
  "%ROOT%\server\mcp\protocol.cpp" "%ROOT%\server\mcp\schema.cpp" ^
  "%ROOT%\server\session.cpp" "%ROOT%\server\annotations.cpp" ^
  "%ROOT%\server\device\agent_client.cpp" -lws2_32
if errorlevel 1 ( echo [FAIL] test_protocol build & exit /b 1 )
echo === test_protocol ===
"%ROOT%\build\pc\test_protocol.exe"
if errorlevel 1 ( echo [FAIL] test_protocol & exit /b 1 )

rem results_get_page paging guard: the bulk segment reader must respect the
rem caller's limit. Search hits are mostly contiguous addresses, so without
rem that bound a single small-page read overruns out_addrs/out_values.
gcc -O2 -Wall -I"%ROOT%" -I"%ROOT%\agentd" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_results_page.exe" "%ROOT%\tests\unit\test_results_page.c" ^
  "%ROOT%\agentd\search.c" "%ROOT%\third_party\cJSON.c"
if errorlevel 1 ( echo [FAIL] test_results_page build & exit /b 1 )

gcc -O2 -Wall -I"%ROOT%" -o "%ROOT%\build\pc\test_elfsym.exe" ^
  "%ROOT%\tests\unit\test_elfsym.c" "%ROOT%\agentd\elfsym.c"
if errorlevel 1 ( echo [FAIL] test_elfsym build & exit /b 1 )

echo === test_version ===
"%ROOT%\build\pc\test_version.exe"
if errorlevel 1 ( echo [FAIL] test_version & exit /b 1 )
echo === test_wire ===
"%ROOT%\build\pc\test_wire.exe"
if errorlevel 1 ( echo [FAIL] test_wire & exit /b 1 )
echo === test_wire_io ===
"%ROOT%\build\pc\test_wire_io.exe"
if errorlevel 1 ( echo [FAIL] test_wire_io & exit /b 1 )
echo === test_wire_malformed ===
"%ROOT%\build\pc\test_wire_malformed.exe"
if errorlevel 1 ( echo [FAIL] test_wire_malformed & exit /b 1 )
echo === test_session ===
"%ROOT%\build\pc\test_session.exe"
if errorlevel 1 ( echo [FAIL] test_session & exit /b 1 )
echo === test_results_page ===
"%ROOT%\build\pc\test_results_page.exe"
if errorlevel 1 ( echo [FAIL] test_results_page & exit /b 1 )
echo === test_elfsym ===
rem The GG core injection chain (libKernelGg.so / lib5_stub) was removed on
rem 2026-10-21; test_elfsym therefore always runs against its own fixture.
"%ROOT%\build\pc\test_elfsym.exe"
if errorlevel 1 ( echo [FAIL] test_elfsym & exit /b 1 )

gcc -O2 -Wall -I"%ROOT%" -I"%ROOT%\agentd" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_search.exe" "%ROOT%\tests\unit\test_search.c" "%ROOT%\agentd\search.c" "%ROOT%\third_party\cJSON.c" -lpthread
if errorlevel 1 ( echo [FAIL] test_search build & exit /b 1 )
echo === test_search ===
"%ROOT%\build\pc\test_search.exe"
if errorlevel 1 ( echo [FAIL] test_search & exit /b 1 )

rem AoB cross-block/fault-page: search_aob carry buffer
gcc -O2 -Wall -I"%ROOT%" -I"%ROOT%\agentd" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_aob.exe" "%ROOT%\tests\unit\test_aob.c" "%ROOT%\agentd\search.c" "%ROOT%\third_party\cJSON.c" -lpthread
if errorlevel 1 ( echo [FAIL] test_aob build & exit /b 1 )

rem multi-region parallel sharding: search_exact thread merge correctness
gcc -O2 -Wall -I"%ROOT%" -I"%ROOT%\agentd" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_parallel.exe" "%ROOT%\tests\unit\test_parallel.c" "%ROOT%\agentd\search.c" "%ROOT%\third_party\cJSON.c" -lpthread
if errorlevel 1 ( echo [FAIL] test_parallel build & exit /b 1 )
echo === test_parallel ===
"%ROOT%\build\pc\test_parallel.exe"
if errorlevel 1 ( echo [FAIL] test_parallel & exit /b 1 )
echo === test_aob ===
"%ROOT%\build\pc\test_aob.exe"
if errorlevel 1 ( echo [FAIL] test_aob & exit /b 1 )

rem T2 maps parsing guardrail: parse_maps_line pure function (single source of truth),
rem covers file maps / anonymous (path blanked) / special segs / paths with spaces / malformed lines.
gcc -O2 -Wall -I"%ROOT%" -I"%ROOT%\agentd" ^
  -o "%ROOT%\build\pc\test_process_maps.exe" "%ROOT%\tests\unit\test_process_maps.c" "%ROOT%\agentd\process.c" -lpthread
if errorlevel 1 ( echo [FAIL] test_process_maps build & exit /b 1 )
echo === test_process_maps ===
"%ROOT%\build\pc\test_process_maps.exe"
if errorlevel 1 ( echo [FAIL] test_process_maps & exit /b 1 )

rem S1 injection guardrail: shell_split_argv / shell_argv_allowed shared with agentd/shell_util.h
gcc -O2 -Wall -I"%ROOT%" -I"%ROOT%\agentd" ^
  -o "%ROOT%\build\pc\test_shell_security.exe" "%ROOT%\tests\unit\test_shell_security.c"
if errorlevel 1 ( echo [FAIL] test_shell_security build & exit /b 1 )
echo === test_shell_security ===
"%ROOT%\build\pc\test_shell_security.exe"
if errorlevel 1 ( echo [FAIL] test_shell_security & exit /b 1 )

rem T3 freeze registry guardrail: add (new / same-addr update / oversize / full-256 reject)
rem / remove / clear / count pure list logic; protects the freeze-value feature.
gcc -O2 -Wall -I"%ROOT%" -I"%ROOT%\agentd" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_freeze.exe" "%ROOT%\tests\unit\test_freeze.c" "%ROOT%\agentd\freeze.c" "%ROOT%\third_party\cJSON.c" -lpthread
if errorlevel 1 ( echo [FAIL] test_freeze build & exit /b 1 )
echo === test_freeze ===
"%ROOT%\build\pc\test_freeze.exe"
if errorlevel 1 ( echo [FAIL] test_freeze & exit /b 1 )

rem region dump/restore pure-function guardrail: header pack/unpack roundtrip,
rem bad magic/version/len rejected, streamed FNV equals one-shot + known vectors.
rem File IO + chunked driver read/write live in cmd_mem.c handlers (itest territory).
gcc -O2 -Wall -I"%ROOT%" -I"%ROOT%\agentd" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_dump.exe" "%ROOT%\tests\unit\test_dump.c" "%ROOT%\agentd\dump.c"
if errorlevel 1 ( echo [FAIL] test_dump build & exit /b 1 )
echo === test_dump ===
"%ROOT%\build\pc\test_dump.exe"
if errorlevel 1 ( echo [FAIL] test_dump & exit /b 1 )

rem T-async memko-ui async task queue concurrency guardrail (BACKLOG P1-7):
rem single-worker serialization (no overlap), FIFO order, no loss/dup under
rem multi-threaded post, shutdown drops queued but finishes running, post-after-shutdown rejected.
g++ -std=c++17 -O2 -Wall -I"%ROOT%" ^
  -o "%ROOT%\build\pc\test_async_runner.exe" "%ROOT%\tests\unit\test_async_runner.cpp" -lpthread
if errorlevel 1 ( echo [FAIL] test_async_runner build & exit /b 1 )
echo === test_async_runner ===
"%ROOT%\build\pc\test_async_runner.exe"
if errorlevel 1 ( echo [FAIL] test_async_runner & exit /b 1 )

rem T6 watch dedup cursor guardrail: rwproc path rwproc_hit_consumed[] reports only new hits,
rem cap-truncated remainder refilled, per-bp independent cursors; ptrace path keeps remainder (fix).
rem Needs posix_stub (MinGW lacks sys/ptrace.h sys/uio.h sys/wait.h signal.h).
gcc -O2 -Wall -I"%ROOT%\tests\unit\posix_stub" -I"%ROOT%" -I"%ROOT%\agentd" -I"%ROOT%\shared" ^
  -o "%ROOT%\build\pc\test_watch.exe" "%ROOT%\tests\unit\test_watch.c" "%ROOT%\agentd\watch.c" -lpthread
if errorlevel 1 ( echo [FAIL] test_watch build & exit /b 1 )
echo === test_watch ===
"%ROOT%\build\pc\test_watch.exe"
if errorlevel 1 ( echo [FAIL] test_watch & exit /b 1 )

rem read-run segment state machine: delivered-prefix accounting, source/destination hole closure.
rem Header-only machine shared with the KO build; mock resolve/copy drive the same source.
gcc -O2 -Wall -I"%ROOT%" -o "%ROOT%\build\pc\test_read_run.exe" ^
  "%ROOT%\tests\unit\test_read_run.c"
if errorlevel 1 ( echo [FAIL] test_read_run build & exit /b 1 )
echo === test_read_run ===
"%ROOT%\build\pc\test_read_run.exe"
if errorlevel 1 ( echo [FAIL] test_read_run & exit /b 1 )

rem mmap_lock probe candidate selection: aligned hit / no candidate / misaligned /
rem ambiguous / mixed noise. Pure picker shared with the KO build, no linux headers.
gcc -O2 -Wall -I"%ROOT%" -o "%ROOT%\build\pc\test_mmap_lock_probe.exe" ^
  "%ROOT%\tests\unit\test_mmap_lock_probe.c"
if errorlevel 1 ( echo [FAIL] test_mmap_lock_probe build & exit /b 1 )
echo === test_mmap_lock_probe ===
"%ROOT%\build\pc\test_mmap_lock_probe.exe"
if errorlevel 1 ( echo [FAIL] test_mmap_lock_probe & exit /b 1 )

rem POSIX branch syntax guardrail: local build takes _WIN32, real agent_client.cpp POSIX timeout branches
rem cannot compile here; use a minimal stub header to -fsyntax-only an X1 timeout logic copy.
g++ -std=c++17 -fsyntax-only -Wall -I"%ROOT%\tests\unit\posix_stub" ^
  "%ROOT%\tests\unit\test_wire_posix_syntax.cpp"
if errorlevel 1 ( echo [FAIL] test_wire_posix_syntax & exit /b 1 )

rem dispatch consistency guardrail: schema.cpp (authoritative tool list) cross-checked
rem against session.cpp (call_tool dispatch) to catch "new/renamed tool wired in only one place".
rem
rem python probe (2026-10-15 fix -- both guardrails below used to be DEAD CODE):
rem   old code:  where python >nul 2>nul && set "PYEXE=python"
rem              if exist "%PYEXE%" ( ...run... ) else ( echo [WARN] skipping )
rem   `if exist` resolves a FILE relative to the cwd -- it does NOT do a PATH lookup.
rem   So with PYEXE=python the [WARN] branch always won and BOTH structural guardrails
rem   were silently skipped on every machine (local and CI), reporting a false green.
rem   Now: probe to a FULL PATH, require a real python 3, and FAIL loudly if none is
rem   found instead of passing silently. Override with GG_SKIP_GUARDRAILS=1 if needed.
rem Explicit GG_PYTHON wins: it is used as-is; if it lacks ruff the ruff guard
rem FAILs naming that interpreter instead of substituting another install.
set "PYEXE="
if defined GG_PYTHON call :probe_ggexe "%GG_PYTHON%"
if defined PYEXE goto :py_chosen

rem Otherwise collect Python 3 candidates (full paths) and prefer one that already
rem carries ruff; if none does, keep the first valid Python 3 and let the ruff
rem guard FAIL loudly instead of skipping.
set "PYCNT=0"
call :probe_collect python
call :probe_collect python3
call :probe_collect py
for /d %%d in ("%LOCALAPPDATA%\Programs\Python\Python3*") do call :probe_collect "%%d\python.exe"
for /d %%d in ("%USERPROFILE%\.workbuddy\binaries\python\versions\*") do call :probe_collect "%%d\python.exe"
for /d %%d in ("%ProgramFiles%\Python3*") do call :probe_collect "%%d\python.exe"

for /l %%i in (1,1,%PYCNT%) do if not defined PYEXE call :pick_ruff %%i
if not defined PYEXE if %PYCNT% GEQ 1 set "PYEXE=%PYCAND1%"

:py_chosen

rem UTF-8 mode: python output must not die on non-GBK chars under cmd ANSI codepage
set "PYTHONUTF8=1"
set "PYTHONIOENCODING=utf-8"

rem NOTE: branch with `goto`, not an if/else-if/else chain -- an unescaped ')'
rem       inside a parenthesised block silently truncates the block in cmd.
if defined PYEXE goto :gg_run_guardrails
if defined GG_SKIP_GUARDRAILS goto :gg_skip_guardrails
goto :gg_no_guardrails

:gg_run_guardrails
echo === dispatch consistency: schema vs session ===
"%PYEXE%" "%ROOT%\tests\unit\check_dispatch_consistency.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] dispatch consistency & exit /b 1 )
echo === kernel-only guardrail: driver.c stays kernel-side ===
"%PYEXE%" "%ROOT%\tests\unit\check_kernel_only.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] kernel-only guardrail & exit /b 1 )
rem F-01 guard: g_rwproc_buf is a process-wide static buffer shared by the search
rem worker pool and the freeze thread. Its request/result copies must stay inside
rem the mutex, otherwise threads overwrite each other's data (silent corruption).
echo === rwproc locking guardrail: shared buffer inside the critical section ===
"%PYEXE%" "%ROOT%\tests\unit\check_rwproc_locking.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] rwproc locking guardrail & exit /b 1 )
rem Kernel rwsem balance guard (external audit 2026-12-06, H-1): in ko/ every function
rem that takes down_read/down_write must release it before each return. The
rem out-of-range branch of get_proc_map_count returned with mmap_lock held, which
rem deadlocks the target process on the next mmap. Regex level: see the script header.
echo === kernel lock balance guardrail: down_read/down_write released before every return ===
"%PYEXE%" "%ROOT%\tests\unit\check_kernel_lock_balance.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] kernel lock balance guardrail & exit /b 1 )
rem Secret-in-log guard (external audit 2026-12-06, H-2): the ephemeral wire key was
rem printed by fprintf(stderr, "...%s", g_wire_key). No argument of log_msg / printf /
rem fprintf may carry a key variable except through strlen / sizeof.
echo === stderr secrets guardrail: no key variable passed to a log call ===
"%PYEXE%" "%ROOT%\tests\unit\check_stderr_secrets.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] stderr secrets guardrail & exit /b 1 )
rem Allocation NULL-check guard (external audit 2026-12-06, M-1): every "x = kmalloc(...)"
rem in ko/ must be followed at once by an if (!x) test. rwProcMem_dev_init used to
rem memset the unchecked result, a NULL deref under memory pressure.
echo === kmalloc null guardrail: every ko/ allocation is checked for NULL right away ===
"%PYEXE%" "%ROOT%\tests\unit\check_kmalloc_null.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] kmalloc null guardrail & exit /b 1 )
rem hwbp detail guard: the module reads hdr->buf_size (the 8th argument of
rem rwproc_call_ex), not the read() count. Passing 0 there made every hit
rem detail fail with -EINVAL while watch_poll silently returned 0 hits.
echo === hwbp detail guardrail: GET_HWBP_HIT_DETAIL carries a non-zero buf_size ===
"%PYEXE%" "%ROOT%\tests\unit\check_hwbp_detail.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] hwbp detail guardrail & exit /b 1 )

rem scalar-return guard: rwproc_call_ex treats the syscall return value as
rem "bytes written back", so a command that returns a scalar (CMD_ANON_GET_FD
rem returns the fd number) trips a bogus "result overflow" as soon as fd > out_cap.
rem Those commands must use rwproc_call(out=NULL).
echo === scalar-return guardrail: scalar commands must not use rwproc_call_ex ===
"%PYEXE%" "%ROOT%\tests\unit\check_scalar_cmd.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] scalar-return guardrail & exit /b 1 )
rem Driver command sync guard: the command numbers are written three times (ko/ header,
rem ko/ .c switch, agentd/driver.h). A number that exists on only one side is silent
rem at compile time and deadly at run time -- the hwbp module used to start at 0 while
rem agentd sent 1-based codes, so cmd=1 landed on CLOSE_PROCESS and put_pid() crashed
rem the kernel. ERR on missing/renamed numbers, WARN on constants nobody calls.
echo === driver command sync guardrail: ko/ header vs ko/ .c vs agentd/driver.h ===
"%PYEXE%" "%ROOT%\tests\unit\check_kernel_cmd_sync.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] driver command sync guardrail & exit /b 1 )
rem Tool parameter drift guard: for every tool, the keys the handler reads out of
rem args must be declared in schema.cpp (otherwise the AI can never pass them --
rem silent feature loss), and every declared key should actually be read.
rem Caught memko_search_range.aligned (schema + agentd had it, PC layer never
rem forwarded it) and memko_hex_dump.save_to (handler supported it, schema did not).
echo === tool parameter guardrail: schema keys vs handler keys ===
"%PYEXE%" "%ROOT%\tests\unit\check_tool_params.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] tool parameter guardrail & exit /b 1 )
rem Driver key plaintext guard (2026-11-27 key rotation): the live key is read from
rem %GG_PROC_MEM_KEY%/%GG_PROC_BP_KEY% or configs\agentd.local.conf and grepped out of
rem every tracked file. Exit code 2 = no key available -> [SKIP], never a silent PASS.
echo === driver key plaintext guard: no live key inside tracked files ===
"%PYEXE%" "%ROOT%\tests\unit\check_key_plaintext.py" "%ROOT%"
set "GG_KR=%ERRORLEVEL%"
if "%GG_KR%"=="2" goto :gg_key_skip
if not "%GG_KR%"=="0" ( echo [FAIL] driver key plaintext guard & exit /b 1 )
goto :gg_key_done
:gg_key_skip
echo [SKIP] driver key plaintext guard - no key in env / configs\agentd.local.conf
:gg_key_done
rem KO wrong-place guard: catch anyone who edited the retired build/rwProcMem33/
rem clone instead of ko/. ko/ (ko/rw-driver, ko/brk-driver) is the only source of truth.
rem Passes (OK) when the retired clone is absent.
echo === KO wrong-place guard: ko/rw-driver,ko/brk-driver (ko/ is source of truth) ===
"%PYEXE%" "%ROOT%\scripts\check_ko_src_sync.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] KO source edited in retired build/rwProcMem33/ - move changes back to ko/ & exit /b 1 )

rem Stale reference guard: renamed or deleted paths must not survive in comments,
rem docstrings, .gitignore or docs. Compilers, build scripts and symbol greps are
rem all blind to that class of reference. Ledger: docs/engineering/RENAMES.json.
echo === stale references: renamed/deleted paths ===
"%PYEXE%" "%ROOT%\scripts\check_stale_refs.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] stale references - see docs\engineering\RENAMES.json & exit /b 1 )

rem Doc numbers guard: PROJECT_MAP.md claims to be the single source of every number in the
rem repo, but nothing verified it. A 2026-12-05 audit found the guardrail count wrong (9 vs
rem 10), all four layer line counts drifted, and a table row naming a file that does not
rem exist (version.c, really ko_version.c). This recomputes every machine-checkable number.
rem It also FAILS when an assertion stops being locatable: a regex that silently matches
rem nothing would otherwise report a false green, which is exactly how both older python
rem guardrails once died while run_tests.bat stayed green.
echo === doc numbers: PROJECT_MAP.md claims vs measured ===
"%PYEXE%" "%ROOT%\tests\unit\check_doc_numbers.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] PROJECT_MAP numbers drifted - update the table & exit /b 1 )

rem Wire dispatch guard: AGENTS.md claimed "new tool = three places in sync, caught by
rem check_dispatch_consistency.py", but that script only reads schema.cpp and
rem session.cpp. The agentd handler was never checked -- a new tool whose case is
rem missing in agentd/main.c compiles clean, passes every guardrail, and only fails
rem on a real device as unknown command. This compares the three sides: GGCMD_*
rem defined in shared/wire_protocol.h, emitted anywhere under server/, and dispatched
rem as case labels under agentd/. Known one-sided entries live in KNOWN_UNSENT with
rem a written reason, and an entry that stops matching is itself an error.
echo === wire dispatch: wire enum vs server emit vs agentd case ===
"%PYEXE%" "%ROOT%\tests\unit\check_wire_dispatch.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] wire dispatch gap - see KNOWN_UNSENT in the checker & exit /b 1 )

rem Tool name reference guard: the tool names are the MCP contract, and 15 files wrote
rem them down besides schema.cpp and session.cpp (ui/main.cpp, tools/*.py, tests/*.py,
rem scripts/*.py). After the gg_ -> memko_ rename, a missed spot compiles clean, passes
rem every other guardrail, and only fails at run time as unknown tool. This scans every
rem quoted tool-name string in the repo and reports: leftover old prefix, names that
rem schema does not declare, and declared names nobody references.
echo === tool refs: schema authority vs every quoted name in the repo ===
"%PYEXE%" "%ROOT%\tests\unit\check_tool_refs.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] tool name reference drift - see tests\unit\check_tool_refs.py & exit /b 1 )

rem UI export contract guard: the 67 cross-TU exports fixed in
rem tests/tools/ui_split/expected_exported.json must each have a header prototype
rem and a non-static definition under ui/. A renamed/lost function or an accidental
rem extra non-static free function fails here. Pure source check, no baseline build.
echo === ui exports: expected prototypes vs non-static definitions ===
"%PYEXE%" "%ROOT%\tests\unit\check_ui_exports.py" "%ROOT%"
if errorlevel 1 ( echo [FAIL] ui export contract drift - see docs\engineering\UI_SPLIT_SPEC.md & exit /b 1 )

goto :gg_guardrails_done

:gg_skip_guardrails
echo [WARN] python not found - structural guardrails SKIPPED because GG_SKIP_GUARDRAILS is set
goto :gg_guardrails_done

:gg_no_guardrails
echo [FAIL] python 3 not found: structural guardrails cannot run.
echo        They catch "tool declared but not dispatched" and
echo        "user-level fallback crept back into driver.c" - do not merge blind.
echo        Fix: install Python 3, or set GG_PYTHON to the full path of python.exe,
echo        or set GG_SKIP_GUARDRAILS=1 to accept the skip explicitly.
exit /b 1

:gg_guardrails_done

rem Code rules guard: naming (functions / macros / globals / types), C-style casts in
rem C++, new[]-delete pairing, malloc-new mixing, duplicate error codes, and format via
rem clang-format --dry-run. Existing violations are frozen in code_rules_baseline.json --
rem the check fails on GROWTH only, so old debt does not block work but new debt cannot
rem land. Rules that cannot be decided statically are listed in the script header as
rem deliberately delegated (RAII, nodiscard, sign mixing) and are NOT silently skipped.
echo === code rules: naming / casts / resources / error codes / format ===
"%PYEXE%" "%ROOT%\scripts\check_code_rules.py"
if errorlevel 1 ( echo [FAIL] code rules: new violations - see output above & exit /b 1 )

rem Python guard 1: format and lint, decided entirely by ruff.toml. When ruff is absent
rem this guard FAILS (exit /b 1) instead of skipping; a silent skip would look like a pass.
echo === python: ruff format + lint ===
"%PYEXE%" -m ruff --version >nul
if errorlevel 1 (
  echo [FAIL] ruff not installed: interpreter %PYEXE% has no ruff module; Python format/lint not checked. Install: python -m pip install ruff==0.9.9
  exit /b 1
)
"%PYEXE%" -m ruff format --check "%ROOT%\scripts" "%ROOT%\tests\unit" "%ROOT%\tests\bench" "%ROOT%\tests\tools\ui_split"
if errorlevel 1 ( echo [FAIL] python format: run ruff format & exit /b 1 )
"%PYEXE%" -m ruff check "%ROOT%\scripts" "%ROOT%\tests\unit" "%ROOT%\tests\bench" "%ROOT%\tests\tools\ui_split"
if errorlevel 1 ( echo [FAIL] python lint: see output above & exit /b 1 )

rem Python guard 2: what ruff cannot see -- main()/sys.exit contract, swallowed
rem exceptions, dropped stderr, missing encoding=/newline= on text IO.
echo === python: script contract / swallowed errors / text encoding ===
"%PYEXE%" "%ROOT%\scripts\check_py_rules.py"
if errorlevel 1 ( echo [FAIL] python rules: see output above & exit /b 1 )

echo [OK] all unit tests passed
endlocal
exit /b 0

:probe_ggexe
rem %~1 = explicit GG_PYTHON (full path or bare name); accept only a real Python 3,
rem keep priority: an explicit interpreter is adopted as-is and must not be swapped
rem for a ruff-bearing other install. Bare names resolve through PATH like probe_collect.
set "CAND="
if "%~1"=="" exit /b 0
if exist "%~1" (
  set "CAND=%~1"
) else (
  for /f "delims=" %%p in ('where "%~1" 2^>nul') do if not defined CAND set "CAND=%%p"
)
if not defined CAND exit /b 0
"%CAND%" -c "import sys;sys.exit(0 if sys.version_info[0]==3 else 1)" >nul
if not errorlevel 1 set "PYEXE=%CAND%"
exit /b 0

:probe_collect
rem %~1 = bare command (PATH lookup) or full path; append valid Python 3 to PYCAND*.
set "CAND="
if "%~1"=="" exit /b 0
if exist "%~1" (
  set "CAND=%~1"
) else (
  for /f "delims=" %%p in ('where "%~1" 2^>nul') do if not defined CAND set "CAND=%%p"
)
if not defined CAND exit /b 0
"%CAND%" -c "import sys;sys.exit(0 if sys.version_info[0]==3 else 1)" >nul
if not errorlevel 1 call :append_cand "%CAND%"
exit /b 0

:append_cand
set /a PYCNT+=1
call set "PYCAND%PYCNT%=%~1"
exit /b 0

:pick_ruff
rem %~1 = candidate index; set PYEXE when that interpreter carries ruff.
call set "CAND=%%PYCAND%~1%%"
"%CAND%" -m ruff --version >nul
if not errorlevel 1 set "PYEXE=%CAND%"
exit /b 0
