package com.airwave.audio

import android.content.Context

class SettingsStore(context: Context) {
    private val prefs = context.getSharedPreferences("airwave_prefs", Context.MODE_PRIVATE)

    var lastHost: String
        get() = prefs.getString("last_host", "") ?: ""
        set(value) = prefs.edit().putString("last_host", value.trim()).apply()

    var lastPort: Int
        get() = prefs.getInt("last_port", 48100)
        set(value) = prefs.edit().putInt("last_port", value).apply()

    var lastServerName: String
        get() = prefs.getString("last_server_name", "") ?: ""
        set(value) = prefs.edit().putString("last_server_name", value).apply()

    var targetLatencyMs: Int
        get() = prefs.getInt("target_latency_ms", 40).coerceIn(20, 100)
        set(value) = prefs.edit().putInt("target_latency_ms", value.coerceIn(20, 100)).apply()

    var usbTargetLatencyMs: Int
        get() = prefs.getInt("usb_target_latency_ms", 15).coerceIn(10, 60)
        set(value) = prefs.edit().putInt("usb_target_latency_ms", value.coerceIn(10, 60)).apply()
}
