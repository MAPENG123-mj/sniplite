/* Saved-capture history: a folder of PNGs under the program directory, so a
 * capture that was pinned can be found again after the program (or the page) closed. */
#pragma once
#include "common.h"

#define HISTORY_LIMIT 20 /* newest files kept; older ones are removed on save */

/* Write a capture into the history folder. Silent: a failure never disturbs capture. */
void history_save(const uint32_t *px, int w, int h);

/* Folder holding the history (program directory + "history"). out: MAX_PATH * 2. */
void history_dir(WCHAR *out, int cap);

/* Fill paths[] with the most recent PNGs, newest first. Each path is a separately
 * allocated buffer owned by the caller; free with history_list_free. paths has room
 * for cap entries. Returns the number of paths actually written (0 when none). */
int history_list(WCHAR **paths, int cap);

void history_list_free(WCHAR **paths, int count);

/* Load a history PNG and pin it at the cursor. false when the file cannot be decoded. */
bool history_restore(const WCHAR *path);
