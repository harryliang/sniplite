/* Editable screenshot history: the original pixels, annotations and undo operations.
 * Records live in the local application-data folder; the overlay keeps only a
 * temporary writable copy of the current screen while a record is being browsed. */
#pragma once
#include "common.h"

void history_capture(void);       /* the current PH_EDIT selection, after a successful copy */
void history_browse(int direction); /* +1: < (newer), -1: > (older) */
void history_leave(void);         /* back to a new selection: restore the live screen */
void history_cancel(void);        /* the overlay is ending: release without uploading */
