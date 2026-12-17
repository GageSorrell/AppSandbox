#pragma once
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Fuzzy filter for the viewer command palette (pure C, no allocation).

   A query matches when its characters (spaces ignored, case-insensitive) appear in order in the
   text. Each matched character scores; contiguous runs and word starts score extra, and skipped
   characters cost a little, so "tcl" ranks "Toggle CLipboard" above "Toggle Cursor Lock". The
   best alignment wins, not the first one found. Only the first PALETTE_FILTER_MAX_TEXT
   characters of the text and PALETTE_FILTER_MAX_QUERY characters of the query take part. */
#define PALETTE_FILTER_MAX_QUERY 32
#define PALETTE_FILTER_MAX_TEXT 160

/* Returns 0 when the text does not match, otherwise a positive score (higher is better). An empty
   query matches everything with score 1 and no positions. When positions is non-NULL it receives
   the ascending indexes of the matched text characters (at most capacity of them) and *count
   their number. */
int palette_filter_score(const wchar_t *query, const wchar_t *text,
                         UINT16 *positions, UINT capacity, UINT *count);

#ifdef __cplusplus
}
#endif
