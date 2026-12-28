package net.siraj.fastcontrol.voice

data class ParsedVoiceActions(
    val clauses: List<String> = emptyList(),
    val stopRequested: Boolean = false,
)

/**
 * Pure deterministic mid-sentence voice clause extractor for live Voice Call mode.
 */
class StreamingVoiceParser {
    private val committedWords = ArrayList<String>()
    private var lastPartialRaw: String = ""

    fun resetUtterance() {
        committedWords.clear()
        lastPartialRaw = ""
    }

    fun onPartial(rawText: String): ParsedVoiceActions {
        val trimmed = rawText.trim()
        if (trimmed.isEmpty()) return ParsedVoiceActions()
        lastPartialRaw = trimmed

        val tail = uncommittedTail(trimmed)
        if (tail.isEmpty()) return ParsedVoiceActions()

        if (isStopCommand(tail)) {
            commitAllWords(trimmed)
            return ParsedVoiceActions(stopRequested = true)
        }

        val emitted = ArrayList<String>()
        var workingTail = tail
        while (true) {
            val split = findStreamingSplit(workingTail) ?: break
            val clause = cleanClause(split.first)
            if (clause.isNotEmpty()) {
                emitted.add(clause)
            }
            committedWords.addAll(tokenizeNormalized(split.first))
            committedWords.addAll(tokenizeNormalized(split.second))
            workingTail = split.third.trim()
        }
        return ParsedVoiceActions(clauses = emitted)
    }

    fun recommendedFlushDelayMs(rawText: String = lastPartialRaw): Long {
        val tail = uncommittedTail(rawText.trim())
        if (tail.isEmpty()) return OPEN_ENDED_PAUSE_MS
        val words = tokenizeNormalized(tail)
        if (words.isEmpty()) return OPEN_ENDED_PAUSE_MS
        if (words.last() in TRAILING_INCOMPLETE_WORDS) return OPEN_ENDED_PAUSE_MS
        if (words.any { it in OPEN_ENDED_CUE_WORDS }) return OPEN_ENDED_PAUSE_MS
        val verb = findActionVerb(words)
        if (verb != null && verb in ATOMIC_FAST_VERBS && words.size <= 5) {
            return ATOMIC_PAUSE_MS
        }
        if (words.size == 1 && words[0] in SINGLE_WORD_COMMANDS) {
            return ATOMIC_PAUSE_MS
        }
        return OPEN_ENDED_PAUSE_MS
    }

    fun flushStablePartial(): ParsedVoiceActions {
        val raw = lastPartialRaw
        if (raw.isEmpty()) return ParsedVoiceActions()
        val tail = uncommittedTail(raw)
        if (tail.isEmpty()) return ParsedVoiceActions()
        if (isStopCommand(tail)) {
            commitAllWords(raw)
            return ParsedVoiceActions(stopRequested = true)
        }
        val words = tokenizeNormalized(tail)
        if (words.isEmpty()) return ParsedVoiceActions()
        if (words.last() in TRAILING_INCOMPLETE_WORDS) return ParsedVoiceActions()
        val cleaned = cleanClause(tail)
        if (cleaned.isEmpty()) return ParsedVoiceActions()
        val isSingleWordAction = words.size == 1 && words[0] in SINGLE_WORD_COMMANDS
        if (words.size >= 2 || isSingleWordAction) {
            commitAllWords(raw)
            return ParsedVoiceActions(clauses = listOf(cleaned))
        }
        return ParsedVoiceActions()
    }

    fun onFinal(rawText: String): ParsedVoiceActions {
        val trimmed = rawText.trim()
        if (trimmed.isEmpty()) {
            resetUtterance()
            return ParsedVoiceActions()
        }
        val tail = uncommittedTail(trimmed)
        resetUtterance()
        if (tail.isEmpty()) return ParsedVoiceActions()
        if (isStopCommand(tail)) {
            return ParsedVoiceActions(stopRequested = true)
        }
        val clauses = splitAllClauses(tail)
        return ParsedVoiceActions(clauses = clauses)
    }

    private fun uncommittedTail(fullText: String): String {
        val rawTokens = fullText.split(WHITESPACE_RX).filter { it.isNotEmpty() }
        if (rawTokens.isEmpty()) return ""
        if (committedWords.isEmpty()) return rawTokens.joinToString(" ")

        val normTokens = rawTokens.map(::normalizeWord)
        var matchIdx = 0
        var rawIdx = 0
        while (matchIdx < committedWords.size && rawIdx < normTokens.size) {
            if (normTokens[rawIdx] == committedWords[matchIdx]) {
                matchIdx++
                rawIdx++
            } else if (normTokens[rawIdx].isEmpty()) {
                rawIdx++
            } else {
                if (rawIdx + 1 < normTokens.size && normTokens[rawIdx + 1] == committedWords[matchIdx]) {
                    rawIdx += 2
                    matchIdx++
                } else {
                    break
                }
            }
        }
        if (matchIdx < committedWords.size) {
            val fallbackIdx = committedWords.size.coerceAtMost(rawTokens.size)
            return rawTokens.drop(fallbackIdx).joinToString(" ").trim()
        }
        return rawTokens.drop(rawIdx).joinToString(" ").trim()
    }

    private fun commitAllWords(fullText: String) {
        committedWords.clear()
        committedWords.addAll(tokenizeNormalized(fullText))
    }

    private fun splitAllClauses(text: String): List<String> {
        val out = ArrayList<String>()
        var remaining = text.trim()
        while (remaining.isNotEmpty()) {
            val split = findStreamingSplit(remaining, requireRightWords = 1)
            if (split == null) {
                val c = cleanClause(remaining)
                if (c.isNotEmpty()) out.add(c)
                break
            }
            val c = cleanClause(split.first)
            if (c.isNotEmpty()) out.add(c)
            remaining = split.third.trim()
        }
        return out
    }

    private fun findStreamingSplit(
        tail: String,
        requireRightWords: Int = 1,
    ): Triple<String, String, String>? {
        val m = CLAUSE_SPLIT_RX.find(tail) ?: return null
        val left = tail.substring(0, m.range.first).trim()
        val connector = m.value.trim()
        val right = tail.substring(m.range.last + 1).trim()

        val leftWords = tokenizeNormalized(left)
        val rightWords = tokenizeNormalized(right)
        if (leftWords.size < 2 || rightWords.size < requireRightWords) {
            return null
        }
        if (connector.equals("and", ignoreCase = true)) {
            val leftStartsWithAction = findActionVerb(leftWords) != null
            val leftIsSearchOrType = leftWords.any { it == "search" || it == "google" || it == "type" }
            val rightStartsWithAction = rightWords.firstOrNull() in ACTION_VERBS
            if (leftIsSearchOrType && !rightStartsWithAction) {
                return null
            }
            if (!leftStartsWithAction && !rightStartsWithAction) {
                return null
            }
        }
        return Triple(left, connector, right)
    }

    private fun findActionVerb(words: List<String>): String? {
        for (w in words.take(4)) {
            if (w in FILLER_WORDS) continue
            return if (w in ACTION_VERBS) w else null
        }
        return null
    }

    private fun isStopCommand(text: String): Boolean {
        val norm = tokenizeNormalized(text).joinToString(" ")
        return norm in STOP_PHRASES
    }

    private fun cleanClause(raw: String): String {
        val cleaned = raw.trim().trimEnd(',', '.', '!', '?').trim()
        return LEADING_CONNECTOR_RX.replace(cleaned, "").trim()
    }

    private fun tokenizeNormalized(text: String): List<String> =
        text.split(WHITESPACE_RX).map(::normalizeWord).filter { it.isNotEmpty() }

    private fun normalizeWord(word: String): String =
        word.lowercase().replace(NON_WORD_RX, "")

    companion object {
        private val WHITESPACE_RX = Regex("\\s+")
        private val NON_WORD_RX = Regex("[^a-z0-9']")
        private val LEADING_CONNECTOR_RX = Regex("^(?:and\\s+then|then|and|also|after\\s+that)\\s+", RegexOption.IGNORE_CASE)
        private val CLAUSE_SPLIT_RX = Regex(
            "\\s+(?:and\\s+then|after\\s+that|then|also|and)\\s+",
            RegexOption.IGNORE_CASE,
        )

        private val FILLER_WORDS = setOf(
            "okay", "ok", "hey", "hi", "um", "uh", "please", "can", "could", "would", "you", "just", "now", "freefall",
        )
        private val ACTION_VERBS = setOf(
            "open", "launch", "start", "close", "minimize", "maximize", "hide", "show", "switch", "focus",
            "go", "scroll", "page", "zoom", "click", "double", "right", "tap", "press", "hit", "type",
            "search", "google", "look", "find", "reload", "refresh", "back", "forward", "next", "previous",
            "new", "undo", "redo", "copy", "paste", "save", "play", "pause", "enter", "return", "escape",
        )
        private val ATOMIC_FAST_VERBS = setOf(
            "open", "launch", "start", "close", "minimize", "maximize", "hide", "show", "switch", "focus",
            "scroll", "page", "zoom", "reload", "refresh", "back", "forward", "next", "previous",
            "new", "undo", "redo", "copy", "paste", "save", "play", "pause", "enter", "return", "escape",
        )
        private val OPEN_ENDED_CUE_WORDS = setOf(
            "search", "google", "look", "find", "type", "write", "ask", "tell",
            "no", "mean", "meant", "actually", "instead", "change", "replace", "wait", "like",
        )
        private val SINGLE_WORD_COMMANDS = setOf(
            "back", "reload", "refresh", "undo", "redo", "copy", "paste", "save", "enter", "return",
            "escape", "play", "pause", "click",
        )
        private val TRAILING_INCOMPLETE_WORDS = setOf(
            "and", "then", "also", "to", "for", "the", "a", "an", "in", "into", "on", "at", "with",
            "of", "off", "about", "from", "by", "as", "like", "or", "but", "my", "your", "this", "that",
            "which", "where", "how", "what", "is", "are", "was", "were", "be", "vs", "versus",
            "open", "search", "google", "type", "click", "press", "go", "switch", "can", "could",
            "please", "mean", "meant", "uh", "um", "no", "not", "actually", "wait", "instead",
        )
        private val STOP_PHRASES = setOf(
            "stop", "cancel", "abort", "stop freefall", "freefall stop", "cancel that", "stop acting",
        )

        const val ATOMIC_PAUSE_MS = 800L
        const val OPEN_ENDED_PAUSE_MS = 1900L
    }
}
