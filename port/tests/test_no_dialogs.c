/* Windows: a failed assert() or abort() prints to stderr instead of opening a dialog box that
 * waits for a click (an unattended test run would hang on it). Linked into every Windows test. */
#ifdef _WIN32
#include <stdlib.h>
#include <windows.h>

__attribute__((constructor)) static void tlg_test_no_dialogs(void) {
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
}
#endif
