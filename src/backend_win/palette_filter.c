#include "palette_filter.h"
#include <wctype.h>

#define MATCH_SCORE      1
#define WORD_START_BONUS 8
#define FIRST_CHAR_BONUS 4
#define CONTIGUOUS_BONUS 6
#define LEADING_GAP_MAX  3  /* skipped characters before the first match cost at most this */
#define SCORE_BASE       100
#define NONE             (-0x40000000)

static BOOL word_start(const wchar_t *text, int j)
{
    wchar_t previous, current = text[j];
    if (j == 0) return TRUE;
    previous = text[j - 1];
    if (!iswalnum(previous)) return TRUE;
    if (iswlower(previous) && iswupper(current)) return TRUE;
    return !iswdigit(previous) && iswdigit(current);
}

static int char_score(const wchar_t *text, int j, BOOL contiguous)
{
    return MATCH_SCORE + (word_start(text, j) ? WORD_START_BONUS : 0) + (j == 0 ? FIRST_CHAR_BONUS : 0) +
        (contiguous ? CONTIGUOUS_BONUS : 0);
}

int palette_filter_score(const wchar_t *query, const wchar_t *text,
                         UINT16 *positions, UINT capacity, UINT *count)
{
    wchar_t q[PALETTE_FILTER_MAX_QUERY], t[PALETTE_FILTER_MAX_TEXT];
    /* from[i][j]: text index of query character i-1 in the best alignment that puts i at j. */
    BYTE from[PALETTE_FILTER_MAX_QUERY][PALETTE_FILTER_MAX_TEXT];
    int previous[PALETTE_FILTER_MAX_TEXT], current[PALETTE_FILTER_MAX_TEXT];
    int n = 0, m = 0, i, j, end = -1, best = NONE;

    if (count) *count = 0;
    if (!text) text = L"";
    for (; query && *query && n < PALETTE_FILTER_MAX_QUERY; ++query)
        if (!iswspace(*query)) q[n++] = (wchar_t)towlower(*query);
    if (!n) return 1;
    for (; text[m] && m < PALETTE_FILTER_MAX_TEXT; ++m) t[m] = (wchar_t)towlower(text[m]);
    if (m < n) return 0;

    for (j = 0; j < m; ++j)
        previous[j] = t[j] == q[0] ? char_score(text, j, FALSE) - (j < LEADING_GAP_MAX ? j : LEADING_GAP_MAX) : NONE;
    for (i = 1; i < n; ++i) {
        /* Gaps cost one point per skipped character, so the best earlier position k < j - 1 is
           the running maximum of previous[k] + k (minus j - 1, applied below). */
        int run = NONE, run_at = -1;
        for (j = 0; j < m; ++j) {
            int value = NONE, at = -1;
            if (j >= 2 && previous[j - 2] != NONE && previous[j - 2] + (j - 2) > run) {
                run = previous[j - 2] + (j - 2);
                run_at = j - 2;
            }
            if (t[j] == q[i]) {
                if (run != NONE) {
                    value = run - (j - 1) + char_score(text, j, FALSE);
                    at = run_at;
                }
                if (j >= 1 && previous[j - 1] != NONE &&
                    previous[j - 1] + char_score(text, j, TRUE) >= value) {
                    value = previous[j - 1] + char_score(text, j, TRUE);
                    at = j - 1;
                }
            }
            current[j] = at >= 0 ? value : NONE;
            from[i][j] = (BYTE)(at >= 0 ? at : 0);
        }
        for (j = 0; j < m; ++j) previous[j] = current[j];
    }
    for (j = 0; j < m; ++j)
        if (previous[j] != NONE && previous[j] > best) { best = previous[j]; end = j; }
    if (end < 0) return 0;

    if (count) *count = (UINT)n;
    if (positions) {
        for (i = n - 1, j = end; i >= 0; --i) {
            if ((UINT)i < capacity) positions[i] = (UINT16)j;
            if (i) j = from[i][j];
        }
        if (count && *count > capacity) *count = capacity;
    }
    return SCORE_BASE + best > 1 ? SCORE_BASE + best : 1;
}
