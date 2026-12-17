/* Command palette fuzzy filter (AppSandbox-d2d.6): subsequence matching, ranking bonuses for
   contiguous runs and word starts, and the reported match positions. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../src/backend_win/palette_filter.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static int score(const wchar_t *query, const wchar_t *text)
{
    return palette_filter_score(query, text, NULL, 0, NULL);
}

static void positions(const wchar_t *query, const wchar_t *text, const UINT16 *expected, UINT n)
{
    UINT16 got[PALETTE_FILTER_MAX_QUERY];
    UINT count = 99, i;
    CHECK(palette_filter_score(query, text, got, PALETTE_FILTER_MAX_QUERY, &count) > 0);
    CHECK(count == n);
    for (i = 0; i < n; ++i) CHECK(got[i] == expected[i]);
}

int main(void)
{
    static const UINT16 shut[] = { 7, 8, 9, 10 };
    static const UINT16 toggle_clip[] = { 6, 19, 20 };
    static const UINT16 later_word[] = { 0, 8 };
    static const UINT16 spaced[] = { 0, 1, 6, 7 };
    static const UINT16 camel[] = { 0, 4 };
    UINT16 few[2];
    UINT count = 0;

    /* Empty and whitespace-only queries match everything without positions. */
    CHECK(score(L"", L"Power: Shut Down") == 1);
    CHECK(score(L"   ", L"anything") == 1);
    CHECK(palette_filter_score(NULL, L"x", few, 2, &count) == 1 && count == 0);

    /* Subsequence, case-insensitive; out-of-order or missing characters do not match. */
    CHECK(score(L"psd", L"Power: Shut Down") > 0);
    CHECK(score(L"PSD", L"power: shut down") > 0);
    CHECK(score(L"dsp", L"Power: Shut Down") == 0);
    CHECK(score(L"x", L"Power: Shut Down") == 0);
    CHECK(score(L"longer than text", L"short") == 0);
    CHECK(score(L"a", NULL) == 0);

    /* Contiguous runs and word starts rank higher than scattered matches. */
    CHECK(score(L"shut", L"Power: Shut Down") > score(L"shut", L"Refresh Output"));
    /* Word-start acronyms rank high too, as in other command palettes. */
    CHECK(score(L"shut", L"Show Hidden Utility Tab") > score(L"shut", L"Refresh Output"));
    CHECK(score(L"clip", L"View: Toggle Share Clipboard") > score(L"clip", L"View: Cursor Lip"));
    CHECK(score(L"sd", L"Power: Shut Down") > score(L"sd", L"Power: Sound"));
    CHECK(score(L"view", L"View: Fullscreen") > score(L"view", L"Power: Revive Window"));
    CHECK(score(L"tf", L"View: Toggle Fullscreen") > score(L"tf", L"View: Toggle Offset"));
    /* A first-character match beats the same match further in. */
    CHECK(score(L"p", L"Power") > score(L"p", L"Stop"));

    /* Positions follow the best alignment, not the first occurrence. */
    positions(L"shut", L"Power: Shut Down", shut, ARRAYSIZE(shut));
    positions(L"tcl", L"View: Toggle Share Clipboard", toggle_clip, ARRAYSIZE(toggle_clip));
    positions(L"vi to", L"View: Toggle Fullscreen", spaced, ARRAYSIZE(spaced));
    positions(L"fs", L"FullScreen", camel, ARRAYSIZE(camel));
    /* An earlier but worse alignment loses to a later word-start alignment. */
    positions(L"ss", L"Session Share", later_word, ARRAYSIZE(later_word));

    /* Positions are truncated to the caller's capacity; the score is unchanged. */
    count = 0;
    CHECK(palette_filter_score(L"shut", L"Power: Shut Down", few, 2, &count) == score(L"shut", L"Power: Shut Down"));
    CHECK(count == 2 && few[0] == 7 && few[1] == 8);

    puts("PASS palette filter: subsequence matching, case folding, contiguous and word-start ranking, best-alignment positions");
    return 0;
}
