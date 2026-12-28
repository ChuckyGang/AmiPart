#ifndef VERSION_H
#define VERSION_H

/* VERNUM is what the AmigaOS "Version" command compares; VERLABEL is what
   people see (window titles, About, release names - CI reads it from here).
   A beta or release candidate has the VERNUM of the version it leads to, a
   VERLABEL with a space in it ("1.1 RC1") and a VERSUFFIX (" RC1"); CI
   publishes those as the rolling "rc" pre-release and a final label as a
   full release tagged v<label>. */
#define AMIPART_VERNUM   "1.1"
#define AMIPART_VERLABEL "1.1 Beta1"
#define AMIPART_VERSUFFIX " Beta1"             /* after the date in $VER */
#define AMIPART_VERDATE  "28.12.2026"      /* dd.mm.yyyy, update with VERNUM */
#define AMIPART_VERSION  "V" AMIPART_VERLABEL
#define AMIPART_VERTITLE "AmiPart " AMIPART_VERSION
/* AmigaOS "Version" command string; defined in main.c (kept alive there). */
#define AMIPART_VERSTRING "$VER: AmiPart " AMIPART_VERNUM " (" AMIPART_VERDATE ")" AMIPART_VERSUFFIX

/* Defined in build.c, recompiled on every build (see Makefile). */
extern const char AmiPart_BuildStamp[];

#endif /* VERSION_H */
