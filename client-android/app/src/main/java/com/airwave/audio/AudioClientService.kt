package com.airwave.audio

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.net.wifi.WifiManager
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import java.util.concurrent.Executors

/**
 * Foreground service that keeps the 2.4 GHz Wi-Fi radio awake (WIFI_MODE_FULL_LOW_LATENCY)
 * and prevents CPU sleep while streaming. All native start/stop calls run on a background
 * executor so the Android UI thread never stalls.
 */
class AudioClientService : Service() {

    private var wifiLock: WifiManager.WifiLock? = null
    private var wakeLock: PowerManager.WakeLock? = null
    private val worker = Executors.newSingleThreadExecutor()

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        createNotificationChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_STOP -> {
                isServiceRunning = false
                currentServerLabel = ""
                currentEndpoint = ""
                worker.execute {
                    stopStreamingSync()
                    stopForeground(STOP_FOREGROUND_REMOVE)
                    stopSelf()
                }
                return START_NOT_STICKY
            }
            ACTION_START -> {
                val host = intent.getStringExtra(EXTRA_HOST) ?: return START_NOT_STICKY
                val port = intent.getIntExtra(EXTRA_PORT, 48100)
                val serverName = intent.getStringExtra(EXTRA_SERVER_NAME).orEmpty().ifBlank { "$host:$port" }
                val latencyMs = intent.getIntExtra(EXTRA_LATENCY_MS, 40)

                startForeground(NOTIFICATION_ID, buildNotification(serverName))
                isServiceRunning = true
                currentServerLabel = serverName
                currentEndpoint = "$host:$port"

                val deviceName = "${Build.MANUFACTURER} ${Build.MODEL}".trim()
                worker.execute {
                    acquireLocks()
                    val ok = NativeAudioBridge.start(host, port, deviceName, latencyMs)
                    if (!ok) {
                        releaseLocks()
                        isServiceRunning = false
                        currentServerLabel = ""
                        currentEndpoint = ""
                        stopForeground(STOP_FOREGROUND_REMOVE)
                        stopSelf()
                    }
                }
            }
        }
        return START_STICKY
    }

    override fun onDestroy() {
        worker.execute { stopStreamingSync() }
        worker.shutdown()
        super.onDestroy()
    }

    private fun stopStreamingSync() {
        NativeAudioBridge.stop()
        releaseLocks()
        isServiceRunning = false
        currentServerLabel = ""
        currentEndpoint = ""
    }

    @Suppress("DEPRECATION")
    private fun acquireLocks() {
        if (wifiLock == null) {
            val wm = applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
            val mode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                WifiManager.WIFI_MODE_FULL_LOW_LATENCY
            } else {
                WifiManager.WIFI_MODE_FULL_HIGH_PERF
            }
            wifiLock = wm?.createWifiLock(mode, "AirWave::LowLatencyWifi")?.apply {
                setReferenceCounted(false)
            }
        }
        if (wifiLock?.isHeld == false) {
            try { wifiLock?.acquire() } catch (_: Exception) {}
        }

        if (wakeLock == null) {
            val pm = getSystemService(Context.POWER_SERVICE) as? PowerManager
            wakeLock = pm?.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "AirWave::AudioWake")?.apply {
                setReferenceCounted(false)
            }
        }
        if (wakeLock?.isHeld == false) {
            try { wakeLock?.acquire() } catch (_: Exception) {}
        }
    }

    private fun releaseLocks() {
        try { if (wifiLock?.isHeld == true) wifiLock?.release() } catch (_: Exception) {}
        try { if (wakeLock?.isHeld == true) wakeLock?.release() } catch (_: Exception) {}
    }

    private fun createNotificationChannel() {
        val nm = getSystemService(NotificationManager::class.java) ?: return
        val ch = NotificationChannel(
            CHANNEL_ID,
            "AirWave Audio Stream",
            NotificationManager.IMPORTANCE_LOW
        ).apply {
            description = "Keeps PC audio streaming active with low Wi-Fi latency"
            setShowBadge(false)
        }
        nm.createNotificationChannel(ch)
    }

    private fun buildNotification(serverName: String): Notification {
        val openIntent = PendingIntent.getActivity(
            this, 0,
            Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        val stopIntent = PendingIntent.getService(
            this, 1,
            Intent(this, AudioClientService::class.java).apply { action = ACTION_STOP },
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )

        return Notification.Builder(this, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.ic_media_play)
            .setContentTitle("AirWave Streaming")
            .setContentText("Connected to $serverName")
            .setContentIntent(openIntent)
            .setOngoing(true)
            .addAction(Notification.Action.Builder(null, "Stop", stopIntent).build())
            .build()
    }

    companion object {
        const val ACTION_START = "com.airwave.audio.START"
        const val ACTION_STOP = "com.airwave.audio.STOP"
        const val EXTRA_HOST = "host"
        const val EXTRA_PORT = "port"
        const val EXTRA_SERVER_NAME = "server_name"
        const val EXTRA_LATENCY_MS = "latency_ms"

        private const val CHANNEL_ID = "airwave_playback"
        private const val NOTIFICATION_ID = 7701

        @Volatile var isServiceRunning: Boolean = false
        @Volatile var currentServerLabel: String = ""
        @Volatile var currentEndpoint: String = ""

        fun start(context: Context, host: String, port: Int, serverName: String, latencyMs: Int) {
            isServiceRunning = true
            currentServerLabel = serverName
            currentEndpoint = "$host:$port"
            val intent = Intent(context, AudioClientService::class.java).apply {
                action = ACTION_START
                putExtra(EXTRA_HOST, host)
                putExtra(EXTRA_PORT, port)
                putExtra(EXTRA_SERVER_NAME, serverName)
                putExtra(EXTRA_LATENCY_MS, latencyMs)
            }
            context.startForegroundService(intent)
        }

        fun stop(context: Context) {
            isServiceRunning = false
            currentServerLabel = ""
            currentEndpoint = ""
            val intent = Intent(context, AudioClientService::class.java).apply {
                action = ACTION_STOP
            }
            context.startService(intent)
        }
    }
}
