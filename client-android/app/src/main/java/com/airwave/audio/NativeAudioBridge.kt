package com.airwave.audio

import androidx.compose.runtime.Immutable

@Immutable
data class ClientStats(
    val running: Boolean = false,
    val connected: Boolean = false,
    val rttMs: Double = 0.0,
    val jitterMs: Double = 0.0,
    val targetDelayMs: Double = 40.0,
    val bufferMs: Double = 0.0,
    val packetsReceived: Long = 0,
    val recoveredFrames: Long = 0,
    val fecUsed: Long = 0,
    val plcUsed: Long = 0,
    val underruns: Long = 0,
    val bitrateKbps: Int = 0,
    val redundancy: Int = 0,
    val oboeLowLatency: Boolean = false,
    val oboeExclusive: Boolean = false
)

object NativeAudioBridge {
    init {
        System.loadLibrary("airwave_client")
    }

    external fun start(host: String, port: Int, deviceName: String, targetLatencyMs: Int, isUsb: Boolean): Boolean
    external fun stop()
    external fun setTargetLatencyMs(ms: Int)
    external fun setVolume(vol: Float)
    private external fun getStats(): DoubleArray
    external fun getLastError(): String
    external fun getDiagnosticsText(): String

    fun readStats(): ClientStats {
        val raw = getStats()
        if (raw.size < 15) return ClientStats()
        return ClientStats(
            running = raw[0] > 0.5,
            connected = raw[1] > 0.5,
            rttMs = raw[2],
            jitterMs = raw[3],
            targetDelayMs = raw[4],
            bufferMs = raw[5],
            packetsReceived = raw[6].toLong(),
            recoveredFrames = raw[7].toLong(),
            fecUsed = raw[8].toLong(),
            plcUsed = raw[9].toLong(),
            underruns = raw[10].toLong(),
            bitrateKbps = raw[11].toInt(),
            redundancy = raw[12].toInt(),
            oboeLowLatency = raw[13] > 0.5,
            oboeExclusive = raw[14] > 0.5
        )
    }
}
