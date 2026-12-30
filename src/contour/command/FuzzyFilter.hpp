// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <optional>
#include <string_view>
#include <vector>

namespace contour::command
{

/// Scoring weights for fuzzyScore(), as data rather than as constants buried in the algorithm — so
/// the ranking can be re-tuned (or a caller can rank differently) without touching the matcher.
///
/// `consecutive` is deliberately as large as `wordStart`. A contiguous run means the user typed a
/// literal substring of the title, which is at least as strong a statement of intent as landing on a
/// word boundary — and if it is scored lower, a long title with many word starts can out-score a short
/// title the query matches outright ("close" would rank "Cancel Long Selection Everywhere" above
/// "Close Tab", since each of its scattered hits lands on a capital).
struct FuzzyWeights
{
    int wordStart = 15;    ///< Matched at the start of a word (the S and V "sv" finds in "Split Vertical").
    int consecutive = 15;  ///< Matched right after the previous match (the run "spl" makes in "Split").
    int leadingGap = -2;   ///< Per candidate character skipped before the FIRST match; capped below.
    int leadingGapMax = 6; ///< Most characters the leading-gap penalty is charged for.
    int gap = -1;          ///< Per candidate character skipped between two matches.
    /// Added when the whole query is one unbroken run starting at a word start ("sett" in "Settings…"), so
    /// that a word the user is spelling out beats a scattering of word-start hits elsewhere ("Set Tab").
    int wordPrefix = 30;
};

/// Scores how well @p query fuzzy-matches @p candidate, case-insensitively.
///
/// The match is a subsequence match — every character of @p query must occur in @p candidate, in
/// order, but not necessarily adjacently. That is what lets "sv" find "Split Vertical" and "tpz"
/// find "Toggle Pane Zoom".
///
/// A query found whole at a word start also earns FuzzyWeights::wordPrefix on that alignment: typing the
/// beginning of a word is the clearest intent a query can state.
///
/// The BEST alignment is scored, not merely the first one found: word-start hits and contiguous runs
/// are rewarded, so "spl" scores "Split Vertical" (where it is a literal prefix) above "Toggle Split
/// Orientation" (where it only appears mid-title). Finding the best alignment rather than greedily
/// taking each earliest-or-word-start occurrence is what keeps the two goals — matching at all, and
/// ranking well — from fighting each other; see the recurrence in the implementation.
///
/// Scores are only comparable within one @p query. An empty @p query matches everything with a score
/// of 0 (the palette shows the full list, unranked).
///
/// @param query     What the user typed.
/// @param candidate The text to match against (a command's title, or its id).
/// @param weights   How to score the match.
/// @return The score (higher is better), or nullopt when @p query is not a subsequence of @p candidate.
[[nodiscard]] std::optional<int> fuzzyScore(std::string_view query,
                                            std::string_view candidate,
                                            FuzzyWeights const& weights = {});

/// The score of a fuzzy match together with the exact characters it landed on.
///
/// @c positions carries one candidate index per query character, in ascending order — the winning
/// alignment fuzzyScore() ranks by. That is what lets the command palette bold the very characters
/// that earned the ranking, rather than guessing at them with a second, possibly different, scan.
struct FuzzyMatch
{
    int score;                  ///< Identical to what fuzzyScore() returns for the same arguments.
    std::vector<int> positions; ///< Candidate index each query character matched, strictly ascending.
};

/// Scores @p query against @p candidate exactly as fuzzyScore() does, and additionally reports which
/// characters of @p candidate the best alignment matched.
///
/// Shares the alignment with fuzzyScore() (the score is byte-for-byte identical); the extra work is a
/// single backtrack over the alignment table, so it is only paid by callers that need the positions.
///
/// @param query     What the user typed.
/// @param candidate The text to match against.
/// @param weights   How to score the match.
/// @return The score and the matched positions, or nullopt when @p query is not a subsequence of
///         @p candidate. An empty @p query yields score 0 and no positions.
[[nodiscard]] std::optional<FuzzyMatch> fuzzyMatch(std::string_view query,
                                                   std::string_view candidate,
                                                   FuzzyWeights const& weights = {});

} // namespace contour::command
