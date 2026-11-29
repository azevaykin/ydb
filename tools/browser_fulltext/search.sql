DECLARE $needle AS Utf8?;
DECLARE $regex AS Utf8?;

$input = Ensure($regex ?? $needle ?? ""u, ($regex IS NULL) != ($needle IS NULL), "Pass exactly one of $needle and $regex");
$pattern = $regex ?? Udf(Re2::Escape)($input);
$anchored = Re2::Capture(@@^(?:\^|\\A)?(?P<word>[[:alnum:]_# ]+)(?:\$|\\z)?$@@);
$probe = CASE WHEN $regex IS NULL THEN Udf(Re2::Escape)(Unicode::Substring($input, 0u, 128u))
    WHEN $input REGEXP @@[\^$]|\\[Az]@@ THEN $anchored($input).word ?? "" ELSE $input END;

$hits = ($text) -> {
    $lines = Unicode::SplitToList(Unicode::ReplaceAll($text, "\r\n"u, "\n"u), "\r\n"u, false);
    $n = ListLength($lines) - IF(ListLast($lines) = ""u, 1ul, 0ul);
    RETURN ListTake(ListFilter(ListEnumerate(ListTake($lines, $n)), ($line) -> ($line.1 REGEXP $pattern)), 20ul);
};
$match = ($text) -> ($text REGEXP $probe AND ($regex IS NULL OR $probe = $regex OR ListHasItems($hits($text))));
$group_hits = ($parts) -> {
    $ordered = ListSort($parts);
    $tails = ListMap(ListSkip($ordered, 1), ($p) -> (Unicode::Substring($p.1, 127u)));
    RETURN $hits(ListHead($ordered).1 || Unicode::JoinFromList($tails, ""u));
};

-- Twenty candidate blocks can contain fewer than twenty distinct matching lines.
$page = SELECT (path, first_line) AS loc FROM browser_source_blocks VIEW block_trigrams
    WHERE $match(text) ORDER BY block_id LIMIT 20;
$page_rows = (SELECT AGGREGATE_LIST(TableRow()) FROM $page) ?? [];
$page_keys = SELECT loc FROM AS_TABLE($page_rows);
$sample = SELECT (path, first_line) AS loc, ListLength($group_hits(AGGREGATE_LIST((block_id, text)))) AS matches
    FROM browser_source_blocks VIEW by_location WHERE (path, first_line) IN $page_keys GROUP BY path, first_line;
$cutoff = SELECT MAX(loc) FROM $sample HAVING SUM(matches) >= 20;
$more = SELECT (path, first_line) AS loc FROM browser_source_blocks VIEW block_trigrams
    WHERE $match(text) LIMIT IF(ListLength($page_rows) = 20 AND $cutoff IS NULL, NULL, 0ul);

-- Include split groups when the regex could match across the overlap.
$bounds = Re2::FindAndConsume(@@\{(?:[0-9]+,)?([0-9]+)\}@@);
$width = ListFold($bounds($input), Unicode::GetLength($input), ($n, $w) ->
    (MinOf(127ul, $w) * MaxOf(1u, CAST($n AS Uint32) ?? 127u)));
$wide = $regex IS NOT NULL AND ($width > 126u OR $input REGEXP @@[*+]|\{[0-9]+,\}@@);
$keys = SELECT (path, first_line) AS loc FROM browser_source_blocks VIEW by_location
    WHERE $wide AND ($cutoff IS NULL OR (path, first_line) <= $cutoff) GROUP BY path, first_line HAVING COUNT(*) > 1
    UNION ALL SELECT loc FROM $page_keys UNION ALL SELECT loc FROM $more;
$found = SELECT path, first_line, $group_hits(AGGREGATE_LIST((block_id, text))) AS hits
    FROM browser_source_blocks VIEW by_location WHERE (path, first_line) IN $keys GROUP BY path, first_line;
SELECT path, first_line + hit.0 AS line_number, hit.1 AS source_line
FROM $found FLATTEN LIST BY hits AS hit
ORDER BY path, line_number LIMIT 20;
