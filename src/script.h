/*
 * script.h - AmiPart script engine.
 */

#ifndef SCRIPT_H
#define SCRIPT_H

#include <exec/types.h>

#ifndef UQUAD
typedef unsigned long long UQUAD;
#endif

/*
 * script_run - execute a AmiPart script file.
 *
 * Each line is one command.  Changes accumulate in memory; only a
 * WRITE command commits anything to disk.
 *
 * dryrun: suppress actual writes (WRITE becomes a no-op that reports
 *         what it would have done).
 * force:  suppress overwrite warnings (e.g. INIT NEW on a disk that
 *         already has an RDB).
 *
 * Returns RETURN_OK, RETURN_ERROR, or RETURN_FAIL.
 */
LONG script_run(const char *filename, BOOL dryrun, BOOL force);

/* ------------------------------------------------------------------ */
/* Argument parsing shared by the script engine and the command line   */
/* (cli.c), so that both accept exactly the same text.  All are        */
/* strict: the whole word must be valid, nothing is guessed and        */
/* nothing wraps around.  FALSE = not valid, *out untouched.           */
/* ------------------------------------------------------------------ */

/* 1+ decimal digits, value <= 0xFFFFFFFF. */
BOOL Arg_Dec(const char *s, ULONG *out);
/* Optional sign, 1+ decimal digits, lo <= value <= hi. */
BOOL Arg_Range(const char *s, LONG lo, LONG hi, LONG *out);
/* DosType: a known name in any case - DOS, PFS, PDS, SFS or AFS plus one
   digit ("pfs3" = "PFS3" = 0x50465303) - or 0x / $ and exactly 8 hex
   digits.  Anything else (0xZZ, three other letters, 7 hex digits) is
   not a type. */
BOOL Arg_DosType(const char *s, ULONG *out);
/* Filesystem version word: 0x / $ and 1-8 hex digits, or decimal. */
BOOL Arg_Version(const char *s, ULONG *out);
/* <digits>[K|M|G] as a byte count; FALSE on junk or 64-bit overflow. */
BOOL Arg_SizeBytes(const char *s, UQUAD *out);
/* The number forms of LOW=: <cylinder>, or <size>[KMG] = the cylinder
   that byte offset lies in (cylinders of heads x sectors x 512). */
BOOL Arg_LowCyl(const char *s, ULONG heads, ULONG sectors, ULONG *out);
/* HIGH=: END (= hi_cyl), +<size>[KMG] (low + whole cylinders - 1), or
   <cylinder>.  FALSE also when the result does not fit 32 bits. */
BOOL Arg_HighCyl(const char *s, ULONG low, ULONG hi_cyl,
                 ULONG heads, ULONG sectors, ULONG *out);

#endif /* SCRIPT_H */
