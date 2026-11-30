/*
 * cli.h - AmiPart CLI mode declarations.
 */

#ifndef CLI_H
#define CLI_H

#include <exec/types.h>

/*
 * Returned by cli_run() when no arguments were supplied on the command
 * line.  Caller (main) should open the GUI instead.
 * Must be negative - AmigaOS RETURN_* codes are >= 0.
 */
#define CLI_NO_ARGS  (-1L)

/*
 * cli_run - parse and dispatch CLI arguments.
 *
 * Called from main() when pr_CLI is non-NULL (shell launch).
 * Uses ReadArgs() on the current input stream.
 *
 * Returns:
 *   CLI_NO_ARGS   - command line was empty; caller should open the GUI.
 *   RETURN_OK     - command ran successfully.
 *   RETURN_WARN   - usage error (bad/missing argument combination).
 *   RETURN_ERROR  - runtime error (ReadArgs failed, device open failed, etc.)
 */
LONG cli_run(void);

/*
 * cli_nowarning - TRUE if the last cli_run() saw NOWARNING/S on the
 * command line.  Used by the GUI path to skip the startup warning
 * when cli_run() returned CLI_NO_ARGS (NOWARNING is not a command on
 * its own, so cli_run still falls through to GUI mode).
 */
BOOL cli_nowarning(void);
/* cli_lowchip - TRUE if LOWCHIP/S was given (GUI keeps SIMPLE_REFRESH windows). */
BOOL cli_lowchip(void);

/*
 * cli_start_target - TRUE if the command line named a device but no
 * command ("AmiPart scsi.device", "AmiPart scsi.device:0", DEV=...).
 * The GUI then starts on that driver's unit list, or - when has_unit -
 * directly in the partition editor for that unit.
 */
BOOL cli_start_target(const char **devname, ULONG *unit, BOOL *has_unit);

#endif /* CLI_H */
