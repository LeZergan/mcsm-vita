/* Signing in to The Interactive Archive from the game's own menu, and sending
 * finished choices once signed in. Only with the "Online Extras" mod on. */
#ifndef MCSM_ONLINE_ACCOUNT_H
#define MCSM_ONLINE_ACCOUNT_H
int mcsm_account_available(void);
/* Signed in, and the archive confirmed it during this start. */
int mcsm_account_signed_in(void);
/* Replaces PlatformHttp::FetchString. Text arguments are the engine's String. */
int mcsm_account_fetch(void *self,char **url,int method,char **body,int seconds,char *headers,char **response);
/* What the last sign-in got: "refused" (401, 403), "answered", or "" for no answer. */
const char *mcsm_account_answer(void);
/* Replace PlatformHttp::PushResource and FetchResource, for cloud saves only. */
int mcsm_account_push(void *self,char **url,void *place,char **name,int size,char *headers,char **response);
int mcsm_account_pull(void *self,char **url,void *place,char **name,int size,char *headers,char **response);
/* The game's "password box", as two keyboard pages. */
void mcsm_account_box_open(void);
int mcsm_account_box_finished(void);
/* 0 when cancelled. Forget both with mcsm_account_box_clear(). */
int mcsm_account_box_result(const char **address,const char **code);
void mcsm_account_box_clear(void);
/* Removes what the game left of the sign-in in the save folder. */
void mcsm_account_tidy(void);
/* The sign-in between starts. Empty text forgets it; free() what comes back. */
void mcsm_account_keep(const char *text);
char *mcsm_account_kept(void);
/* The account page: one "name\nvalue\n" text with what is where (no sign-in
 * secrets), and its switches ("send on", "updates off", ...). */
const char *mcsm_account_info(void);
void mcsm_account_set(const char *word);
/* Choice lists: "yes" when the save's choices changed since they were last sent.
 * mcsm_account_choices_queued() records them as sent once the archive has them. */
const char *mcsm_account_choices_due(const char *file);
void mcsm_account_choices_queued(const char *file);
/* "waiting", "sent" or "failed", for the lists queued last. */
const char *mcsm_account_choices_state(void);
/* Start switches for the archive's percentages and news (default on). */
int mcsm_account_updates_on(void);
/* Lua for the menu: the account page when available, no dead entries otherwise. */
const char *mcsm_account_menu_script(void);
#endif
