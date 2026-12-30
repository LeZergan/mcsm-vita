#ifndef MCSM_SYSTEM_DIALOG_H
#define MCSM_SYSTEM_DIALOG_H
/* The Vita's own message dialog for setup progress and setup errors, shown over
 * the LiveArea picture before the renderer exists. One thread owns GXM and the
 * dialog for its whole life; these calls only post requests to it.
 *
 * Every call returns 0 when the dialog cannot be used (the renderer already owns
 * GXM, or memory ran out); callers then fall back to the CPU-drawn screen. */

/* Show or update a progress bar. `percent` < 0 = unknown, the bar stays put. */
int mcsm_sysdlg_progress(const char *text, int percent);
/* Blocking message with one OK button. Returns 1 once it was shown and closed. */
int mcsm_sysdlg_message(const char *text);
/* Ends the dialog and returns GXM and its memory; the panel is left black. */
void mcsm_sysdlg_close(void);
int mcsm_sysdlg_active(void);
/* ALL-CAPS loader text ("CHECK FREE SPACE ON UX0") as a sentence for the
 * system font, keeping short names such as OBB and APK. Other text is copied. */
void mcsm_sysdlg_sentence(const char *in, char *out, unsigned cap);
#endif
