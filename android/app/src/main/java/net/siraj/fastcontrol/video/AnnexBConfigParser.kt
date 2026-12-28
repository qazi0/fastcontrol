package net.siraj.fastcontrol.video

import net.siraj.fastcontrol.bridge.MdConstants
import java.io.ByteArrayOutputStream

data class ParsedAnnexBFrame(
    val csd0: ByteArray?,
    val csd1: ByteArray?,
    val pictureData: ByteArray,
    val hasConfig: Boolean,
    val hasIdr: Boolean,
) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is ParsedAnnexBFrame) return false
        return csd0.contentEquals(other.csd0) &&
            csd1.contentEquals(other.csd1) &&
            pictureData.contentEquals(other.pictureData) &&
            hasConfig == other.hasConfig &&
            hasIdr == other.hasIdr
    }

    override fun hashCode(): Int {
        var r = csd0?.contentHashCode() ?: 0
        r = 31 * r + (csd1?.contentHashCode() ?: 0)
        r = 31 * r + pictureData.contentHashCode()
        r = 31 * r + hasConfig.hashCode()
        r = 31 * r + hasIdr.hashCode()
        return r
    }
}

/**
 * Splits Annex-B HEVC or H.264/AVC bitstreams into codec-specific configuration
 * buffers (csd-0 / csd-1) and picture NAL units so MediaCodec can be configured
 * cleanly and restored after flush/reconfigure.
 *
 * Strictly requires VPS+SPS+PPS for HEVC and SPS+PPS for AVC to set [hasConfig].
 */
object AnnexBConfigParser {
    private val START_CODE_4 = byteArrayOf(0, 0, 0, 1)

    fun parse(codecType: Int, data: ByteArray, length: Int = data.size): ParsedAnnexBFrame {
        val safeLen = length.coerceIn(0, data.size)
        val naluRanges = findNalUnits(data, safeLen)
        if (naluRanges.isEmpty()) {
            return ParsedAnnexBFrame(
                csd0 = null,
                csd1 = null,
                pictureData = data.copyOf(safeLen),
                hasConfig = false,
                hasIdr = false,
            )
        }

        val csd0Out = ByteArrayOutputStream()
        val csd1Out = ByteArrayOutputStream()
        val picOut = ByteArrayOutputStream()
        var hasVps = false
        var hasSps = false
        var hasPps = false
        var hasIdr = false

        for ((start, end) in naluRanges) {
            if (start >= end) continue
            val header0 = data[start].toInt() and 0xFF
            val naluLen = end - start

            if (codecType == MdConstants.CODEC_HEVC) {
                val nalType = (header0 shr 1) and 0x3F
                when (nalType) {
                    32 -> {
                        hasVps = true
                        csd0Out.write(START_CODE_4)
                        csd0Out.write(data, start, naluLen)
                    }
                    33 -> {
                        hasSps = true
                        csd0Out.write(START_CODE_4)
                        csd0Out.write(data, start, naluLen)
                    }
                    34 -> {
                        hasPps = true
                        csd0Out.write(START_CODE_4)
                        csd0Out.write(data, start, naluLen)
                    }
                    else -> {
                        if (nalType in 16..21) {
                            hasIdr = true
                        }
                        picOut.write(START_CODE_4)
                        picOut.write(data, start, naluLen)
                    }
                }
            } else {
                val nalType = header0 and 0x1F
                when (nalType) {
                    7 -> {
                        hasSps = true
                        csd0Out.write(START_CODE_4)
                        csd0Out.write(data, start, naluLen)
                    }
                    8 -> {
                        hasPps = true
                        csd1Out.write(START_CODE_4)
                        csd1Out.write(data, start, naluLen)
                    }
                    else -> {
                        if (nalType == 5) {
                            hasIdr = true
                        }
                        picOut.write(START_CODE_4)
                        picOut.write(data, start, naluLen)
                    }
                }
            }
        }

        val hasCompleteConfig = if (codecType == MdConstants.CODEC_HEVC) {
            hasVps && hasSps && hasPps
        } else {
            hasSps && hasPps
        }

        val csd0Bytes = if (hasCompleteConfig && csd0Out.size() > 0) csd0Out.toByteArray() else null
        val csd1Bytes = if (hasCompleteConfig && codecType == MdConstants.CODEC_H264 && csd1Out.size() > 0) {
            csd1Out.toByteArray()
        } else {
            null
        }

        return ParsedAnnexBFrame(
            csd0 = csd0Bytes,
            csd1 = csd1Bytes,
            pictureData = picOut.toByteArray(),
            hasConfig = hasCompleteConfig,
            hasIdr = hasIdr,
        )
    }

    private fun findNalUnits(data: ByteArray, length: Int): List<Pair<Int, Int>> {
        val starts = ArrayList<Pair<Int, Int>>(8)
        var i = 0
        while (i + 2 < length) {
            if (data[i] == 0.toByte() && data[i + 1] == 0.toByte()) {
                if (data[i + 2] == 1.toByte()) {
                    starts.add(i to (i + 3))
                    i += 3
                    continue
                } else if (i + 3 < length && data[i + 2] == 0.toByte() && data[i + 3] == 1.toByte()) {
                    starts.add(i to (i + 4))
                    i += 4
                    continue
                }
            }
            i++
        }
        if (starts.isEmpty()) return emptyList()

        val ranges = ArrayList<Pair<Int, Int>>(starts.size)
        for (idx in starts.indices) {
            val payloadStart = starts[idx].second
            val payloadEnd = if (idx + 1 < starts.size) starts[idx + 1].first else length
            if (payloadStart < payloadEnd) {
                ranges.add(payloadStart to payloadEnd)
            }
        }
        return ranges
    }
}
