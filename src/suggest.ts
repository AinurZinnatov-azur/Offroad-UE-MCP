/**
 * "Did you mean" suggestions for mistyped action and category names.
 *
 * Shared by the full-mode dispatcher (src/types.ts) and the micro gateway
 * (src/lean-context.ts): both reject an unknown name and both should offer the
 * closest real names instead of leaving a weak model to guess. Ranking order
 * per the plan: exact case-insensitive match, then prefix, then substring,
 * then Levenshtein distance <= 3. Deterministic; no dependencies.
 */

/** Classic Levenshtein distance between two strings (case sensitive). */
function levenshtein(a: string, b: string): number {
  if (a === b) return 0;
  if (a.length === 0) return b.length;
  if (b.length === 0) return a.length;
  let prev = Array.from({ length: b.length + 1 }, (_, j) => j);
  for (let i = 1; i <= a.length; i++) {
    const curr = [i];
    for (let j = 1; j <= b.length; j++) {
      curr[j] = Math.min(
        prev[j] + 1, // deletion
        curr[j - 1] + 1, // insertion
        prev[j - 1] + (a[i - 1] === b[j - 1] ? 0 : 1), // substitution
      );
    }
    prev = curr;
  }
  return prev[b.length];
}

/**
 * Rank `candidates` by closeness to `input` and return up to `limit` of them.
 * Candidates that match neither a prefix/substring nor stay within Levenshtein
 * distance 3 are dropped; ties keep the input order. Empty input suggests
 * nothing rather than echoing every candidate.
 */
export function suggestNames(input: string, candidates: string[], limit = 3): string[] {
  const needle = input.trim().toLowerCase();
  if (!needle || limit <= 0) return [];

  const scored: Array<{ name: string; rank: number }> = [];
  for (const name of candidates) {
    const hay = name.toLowerCase();
    let rank: number;
    if (hay === needle) rank = 0;
    else if (hay.startsWith(needle)) rank = 1;
    else if (hay.includes(needle)) rank = 2;
    else if (levenshtein(needle, hay) <= 3) rank = 3;
    else continue;
    scored.push({ name, rank });
  }
  scored.sort((a, b) => a.rank - b.rank);
  return scored.slice(0, limit).map((s) => s.name);
}

/**
 * The "Did you mean: a, b" clause shared by the unknown-name error messages.
 * Returns an empty string when nothing is close enough, so callers can append
 * it unconditionally.
 */
export function didYouMeanClause(input: string, candidates: string[], limit = 3): string {
  const suggestions = suggestNames(input, candidates, limit);
  return suggestions.length > 0 ? ` Did you mean: ${suggestions.join(", ")}?` : "";
}