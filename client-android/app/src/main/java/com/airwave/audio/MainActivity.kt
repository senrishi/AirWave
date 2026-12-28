package com.airwave.audio

import android.Manifest
import android.annotation.SuppressLint
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.PowerManager
import android.provider.Settings
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.SystemBarStyle
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.relocation.BringIntoViewRequester
import androidx.compose.foundation.relocation.bringIntoViewRequester
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.focus.onFocusChanged
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.content.ContextCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlin.math.roundToInt

// Strictly minimal monochrome palette — flat low-overdraw containers for fast rendering
private val BgBlack = Color(0xFF0A0A0B)
private val SurfaceCard = Color(0xFF141416)
private val SurfaceInner = Color(0xFF0F0F11)
private val BorderColor = Color(0xFF242428)
private val AccentWhite = Color(0xFFFFFFFF)
private val TextMuted = Color(0xFF8A8A91)
private val CardShape = RoundedCornerShape(14.dp)
private val InnerShape = RoundedCornerShape(10.dp)
private val PillShape = RoundedCornerShape(50)

class MainActivity : ComponentActivity() {
    private val notifPermLauncher = registerForActivityResult(
        ActivityResultContracts.RequestPermission()
    ) {}

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge(
            statusBarStyle = SystemBarStyle.dark(android.graphics.Color.TRANSPARENT),
            navigationBarStyle = SystemBarStyle.dark(android.graphics.Color.TRANSPARENT)
        )

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
            ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS)
            != PackageManager.PERMISSION_GRANTED
        ) {
            notifPermLauncher.launch(Manifest.permission.POST_NOTIFICATIONS)
        }

        val store = SettingsStore(this)
        setContent {
            MaterialTheme(
                colorScheme = darkColorScheme(
                    primary = AccentWhite,
                    onPrimary = BgBlack,
                    background = BgBlack,
                    onBackground = AccentWhite,
                    surface = SurfaceCard,
                    onSurface = AccentWhite,
                    outline = BorderColor,
                    surfaceVariant = SurfaceInner,
                    onSurfaceVariant = TextMuted
                )
            ) {
                AirWaveScreen(store)
            }
        }
    }
}

@OptIn(ExperimentalFoundationApi::class)
@SuppressLint("BatteryLife")
@Composable
private fun AirWaveScreen(store: SettingsStore) {
    val context = LocalContext.current
    val lifecycleOwner = LocalLifecycleOwner.current
    val scope = rememberCoroutineScope()
    val manualConnectRequester = remember { BringIntoViewRequester() }

    var manualIp by remember { mutableStateOf(store.lastHost) }
    var manualPort by remember { mutableStateOf(store.lastPort.toString()) }
    var wifiTargetLatency by remember { mutableStateOf(store.targetLatencyMs.toFloat()) }
    var usbTargetLatency by remember { mutableStateOf(store.usbTargetLatencyMs.toFloat()) }
    var servers by remember { mutableStateOf<List<DiscoveredServer>>(emptyList()) }
    var scanning by remember { mutableStateOf(false) }
    var statusMessage by remember { mutableStateOf<String?>(null) }

    var isRunning by remember { mutableStateOf(AudioClientService.isServiceRunning) }
    var activeEndpoint by remember { mutableStateOf(AudioClientService.currentEndpoint) }
    var activeName by remember { mutableStateOf(AudioClientService.currentServerLabel) }
    var activeIsUsb by remember { mutableStateOf(AudioClientService.currentIsUsb) }
    var usbTetherUp by remember { mutableStateOf(ServerDiscovery.isUsbTetheringActive()) }

    val pm = remember { context.getSystemService(Context.POWER_SERVICE) as? PowerManager }
    var batteryOptimized by remember {
        mutableStateOf(pm?.isIgnoringBatteryOptimizations(context.packageName) == false)
    }

    // Use USB low-latency slider when connected over USB or when idle with USB tethering on
    val sliderIsUsb = if (isRunning) activeIsUsb else usbTetherUp
    val currentSliderValue = if (sliderIsUsb) usbTargetLatency else wifiTargetLatency
    val sliderMin = if (sliderIsUsb) 10f else 20f
    val sliderMax = if (sliderIsUsb) 60f else 100f

    fun refreshDiscovery() {
        if (scanning) return
        scanning = true
        usbTetherUp = ServerDiscovery.isUsbTetheringActive()
        scope.launch {
            servers = ServerDiscovery.scan(context)
            usbTetherUp = ServerDiscovery.isUsbTetheringActive()
            scanning = false
        }
    }

    fun syncActiveState() {
        isRunning = AudioClientService.isServiceRunning
        activeEndpoint = AudioClientService.currentEndpoint
        activeName = AudioClientService.currentServerLabel
        activeIsUsb = AudioClientService.currentIsUsb
        usbTetherUp = ServerDiscovery.isUsbTetheringActive()
    }

    fun clearAfterDisconnect(reason: String?) {
        AudioClientService.stop(context)
        isRunning = false
        activeEndpoint = ""
        activeName = ""
        activeIsUsb = false
        if (!reason.isNullOrBlank()) {
            statusMessage = reason
        }
        refreshDiscovery()
    }

    fun connectTo(host: String, port: Int, displayName: String, isUsb: Boolean) {
        val cleanHost = host.trim()
        if (cleanHost.isEmpty()) {
            statusMessage = "Enter a valid IP address"
            return
        }
        if (port !in 1024..65535) {
            statusMessage = "Port must be between 1024 and 65535"
            return
        }
        val label = displayName.ifBlank { "$cleanHost:$port" }
        val chosenLatency = (if (isUsb) usbTargetLatency else wifiTargetLatency).roundToInt()

        store.lastHost = cleanHost
        store.lastPort = port
        store.lastServerName = label
        manualIp = cleanHost
        manualPort = port.toString()
        statusMessage = null

        AudioClientService.start(context, cleanHost, port, label, chosenLatency, isUsb)
        syncActiveState()
    }

    // Check battery opt, USB tethering status, and resync on resume; only auto-scan when idle
    DisposableEffect(lifecycleOwner) {
        val observer = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_RESUME) {
                batteryOptimized = pm?.isIgnoringBatteryOptimizations(context.packageName) == false
                syncActiveState()
                if (!AudioClientService.isServiceRunning) {
                    refreshDiscovery()
                }
            }
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        onDispose { lifecycleOwner.lifecycle.removeObserver(observer) }
    }

    Column(
        modifier = Modifier
            .fillMaxSize()
            .background(BgBlack)
            .safeDrawingPadding()
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 20.dp, vertical = 16.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)
    ) {
        // Header
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(bottom = 2.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = "AirWave",
                    fontSize = 24.sp,
                    fontWeight = FontWeight.SemiBold,
                    color = AccentWhite,
                    letterSpacing = (-0.5).sp,
                    maxLines = 1
                )
                Text(
                    text = if (isRunning && activeName.isNotBlank()) {
                        val mode = if (activeIsUsb) "USB" else "Wi-Fi"
                        "$mode · $activeName"
                    } else {
                        "PC Audio Stream"
                    },
                    fontSize = 13.sp,
                    color = TextMuted
                )
            }

            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier
                    .clip(PillShape)
                    .background(SurfaceCard)
                    .padding(horizontal = 12.dp, vertical = 6.dp)
            ) {
                Box(
                    modifier = Modifier
                        .size(7.dp)
                        .clip(CircleShape)
                        .background(if (isRunning) AccentWhite else TextMuted)
                )
                Spacer(Modifier.width(7.dp))
                Text(
                    text = if (isRunning) "Live" else "Idle",
                    fontSize = 12.sp,
                    fontWeight = FontWeight.Medium,
                    color = if (isRunning) AccentWhite else TextMuted,
                    maxLines = 1,
                    softWrap = false
                )
            }
        }

        // Isolated live stats card (auto-clears when server sends BYE or times out)
        if (isRunning) {
            ActiveStreamCard(
                serverLabel = activeName.ifBlank { "PC Server" },
                endpoint = activeEndpoint,
                isUsb = activeIsUsb,
                onStop = { clearAfterDisconnect(null) },
                onServerDisconnected = { reason -> clearAfterDisconnect(reason) }
            )
        }

        // Target Buffer Slider (automatically adapts range & saved default for USB vs Wi-Fi)
        FlatCard {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween
            ) {
                Text(
                    text = if (sliderIsUsb) "Target Buffer (USB)" else "Target Buffer (Wi-Fi)",
                    fontSize = 14.sp,
                    fontWeight = FontWeight.Medium,
                    color = AccentWhite,
                    modifier = Modifier.weight(1f)
                )
                Text(
                    text = "${currentSliderValue.roundToInt()} ms",
                    fontSize = 14.sp,
                    fontWeight = FontWeight.SemiBold,
                    color = AccentWhite,
                    maxLines = 1,
                    softWrap = false
                )
            }
            Slider(
                value = currentSliderValue.coerceIn(sliderMin, sliderMax),
                onValueChange = {
                    val ms = it.roundToInt()
                    if (sliderIsUsb) {
                        usbTargetLatency = it
                        store.usbTargetLatencyMs = ms
                    } else {
                        wifiTargetLatency = it
                        store.targetLatencyMs = ms
                    }
                    if (isRunning && activeIsUsb == sliderIsUsb) {
                        NativeAudioBridge.setTargetLatencyMs(ms)
                    }
                },
                valueRange = sliderMin..sliderMax,
                colors = SliderDefaults.colors(
                    thumbColor = AccentWhite,
                    activeTrackColor = AccentWhite,
                    inactiveTrackColor = BorderColor
                )
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween
            ) {
                Text("${sliderMin.roundToInt()} ms", fontSize = 11.sp, color = TextMuted)
                Text(
                    if (sliderIsUsb) "15 ms recommended" else "40 ms recommended",
                    fontSize = 11.sp,
                    color = TextMuted
                )
                Text("${sliderMax.roundToInt()} ms", fontSize = 11.sp, color = TextMuted)
            }
        }

        // USB Tethering shortcut card
        FlatCard {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(12.dp)
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = if (usbTetherUp) "USB Tethering Active" else "USB Tethering",
                        fontSize = 14.sp,
                        fontWeight = FontWeight.Medium,
                        color = AccentWhite
                    )
                    Spacer(Modifier.height(2.dp))
                    Text(
                        text = if (usbTetherUp) "Ultra-low latency cable link ready. Tap Scan if PC isn't listed."
                        else "Use a USB cable for ultra-low latency with zero Wi-Fi drops.",
                        fontSize = 12.sp,
                        color = TextMuted
                    )
                }
                Text(
                    text = if (usbTetherUp) "Settings" else "Enable",
                    color = AccentWhite,
                    fontSize = 12.sp,
                    fontWeight = FontWeight.SemiBold,
                    maxLines = 1,
                    softWrap = false,
                    modifier = Modifier
                        .clip(RoundedCornerShape(8.dp))
                        .border(1.dp, BorderColor, RoundedCornerShape(8.dp))
                        .clickable { ServerDiscovery.openTetheringSettings(context) }
                        .padding(horizontal = 14.dp, vertical = 7.dp)
                )
            }
        }

        // Auto-Discovery Card
        FlatCard {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween
            ) {
                Text(
                    text = "Nearby PCs",
                    fontSize = 14.sp,
                    fontWeight = FontWeight.Medium,
                    color = AccentWhite,
                    modifier = Modifier.weight(1f)
                )
                Text(
                    text = if (scanning) "Scanning..." else "Scan",
                    color = if (scanning) TextMuted else AccentWhite,
                    fontSize = 13.sp,
                    fontWeight = FontWeight.Medium,
                    maxLines = 1,
                    softWrap = false,
                    modifier = Modifier
                        .clip(RoundedCornerShape(8.dp))
                        .clickable(enabled = !scanning) { refreshDiscovery() }
                        .padding(horizontal = 10.dp, vertical = 6.dp)
                )
            }

            Spacer(Modifier.height(8.dp))

            if (servers.isEmpty()) {
                Text(
                    text = if (scanning) "Searching Wi-Fi and USB tethering..."
                    else "No PCs found. Tap Scan to refresh, or connect manually below.",
                    fontSize = 12.sp,
                    color = TextMuted,
                    lineHeight = 17.sp
                )
            } else {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    servers.forEach { server ->
                        val isConnectedHere = isRunning && activeEndpoint == server.endpoint
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clip(InnerShape)
                                .background(SurfaceInner)
                                .then(
                                    if (isConnectedHere) Modifier.border(1.dp, AccentWhite, InnerShape)
                                    else Modifier
                                )
                                .clickable(enabled = !isConnectedHere) {
                                    connectTo(server.host, server.audioPort, server.name, server.isUsb)
                                }
                                .padding(horizontal = 14.dp, vertical = 12.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(12.dp)
                        ) {
                            Column(modifier = Modifier.weight(1f)) {
                                Text(
                                    text = server.name,
                                    fontSize = 14.sp,
                                    fontWeight = FontWeight.SemiBold,
                                    color = AccentWhite
                                )
                                Spacer(Modifier.height(3.dp))
                                Text(
                                    text = "${server.host}:${server.audioPort}",
                                    fontSize = 12.sp,
                                    color = TextMuted
                                )
                                Spacer(Modifier.height(1.dp))
                                Text(
                                    text = if (server.isUsb) "USB · ${server.bitrateKbps} kbps"
                                    else "Wi-Fi · ${server.bitrateKbps} kbps",
                                    fontSize = 12.sp,
                                    color = TextMuted
                                )
                            }
                            Text(
                                text = if (isConnectedHere) "Connected" else "Connect",
                                fontSize = 13.sp,
                                fontWeight = FontWeight.SemiBold,
                                color = AccentWhite,
                                maxLines = 1,
                                softWrap = false
                            )
                        }
                    }
                }
            }
        }

        // Manual Connect Card
        Box(modifier = Modifier.bringIntoViewRequester(manualConnectRequester)) {
            FlatCard {
                Text(
                    text = "Manual Connect",
                    fontSize = 14.sp,
                    fontWeight = FontWeight.Medium,
                    color = AccentWhite,
                    maxLines = 1
                )
                Spacer(Modifier.height(10.dp))
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    OutlinedTextField(
                        value = manualIp,
                        onValueChange = { input ->
                            val (parsedHost, parsedPort) = ServerDiscovery.parseEndpointInput(input, manualPort)
                            manualIp = parsedHost
                            if (input.contains(':') && parsedPort != null) {
                                manualPort = parsedPort.toString()
                            }
                        },
                        label = { Text("IP Address", maxLines = 1) },
                        placeholder = { Text("192.168.42.45") },
                        singleLine = true,
                        modifier = Modifier
                            .weight(1.7f)
                            .onFocusChanged { fs ->
                                if (fs.isFocused) {
                                    scope.launch {
                                        delay(220)
                                        manualConnectRequester.bringIntoView()
                                    }
                                }
                            },
                        colors = OutlinedTextFieldDefaults.colors(
                            focusedBorderColor = AccentWhite,
                            unfocusedBorderColor = BorderColor,
                            focusedLabelColor = AccentWhite,
                            unfocusedLabelColor = TextMuted,
                            cursorColor = AccentWhite
                        )
                    )
                    OutlinedTextField(
                        value = manualPort,
                        onValueChange = { manualPort = it.filter { ch -> ch.isDigit() } },
                        label = { Text("Port", maxLines = 1) },
                        placeholder = { Text("48100") },
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        modifier = Modifier
                            .weight(1f)
                            .onFocusChanged { fs ->
                                if (fs.isFocused) {
                                    scope.launch {
                                        delay(220)
                                        manualConnectRequester.bringIntoView()
                                    }
                                }
                            },
                        colors = OutlinedTextFieldDefaults.colors(
                            focusedBorderColor = AccentWhite,
                            unfocusedBorderColor = BorderColor,
                            focusedLabelColor = AccentWhite,
                            unfocusedLabelColor = TextMuted,
                            cursorColor = AccentWhite
                        )
                    )
                }

                if (!statusMessage.isNullOrBlank()) {
                    Spacer(Modifier.height(8.dp))
                    Text(statusMessage!!, fontSize = 12.sp, color = TextMuted)
                }

                Spacer(Modifier.height(12.dp))
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .clip(RoundedCornerShape(10.dp))
                        .background(AccentWhite)
                        .clickable {
                            val (ip, parsedPort) = ServerDiscovery.parseEndpointInput(manualIp, manualPort)
                            val port = parsedPort ?: 48100
                            val matched = servers.firstOrNull { it.endpoint == "$ip:$port" }
                            val knownName = matched?.name
                                ?: store.lastServerName.takeIf { store.lastHost == ip }
                                ?: "$ip:$port"
                            val isUsb = matched?.isUsb ?: ServerDiscovery.isHostOnUsb(ip)
                            connectTo(ip, port, knownName, isUsb)
                        }
                        .padding(vertical = 12.dp),
                    contentAlignment = Alignment.Center
                ) {
                    Text(
                        text = "Connect",
                        fontSize = 14.sp,
                        fontWeight = FontWeight.SemiBold,
                        color = BgBlack,
                        maxLines = 1
                    )
                }
            }
        }

        if (batteryOptimized) {
            FlatCard {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(12.dp)
                ) {
                    Column(modifier = Modifier.weight(1f)) {
                        Text(
                            text = "Unrestricted Battery",
                            fontSize = 13.sp,
                            fontWeight = FontWeight.Medium,
                            color = AccentWhite
                        )
                        Text(
                            text = "Keeps audio and network awake with screen off.",
                            fontSize = 12.sp,
                            color = TextMuted
                        )
                    }
                    Text(
                        text = "Allow",
                        color = AccentWhite,
                        fontSize = 12.sp,
                        fontWeight = FontWeight.SemiBold,
                        maxLines = 1,
                        softWrap = false,
                        modifier = Modifier
                            .clip(RoundedCornerShape(8.dp))
                            .border(1.dp, BorderColor, RoundedCornerShape(8.dp))
                            .clickable {
                                try {
                                    context.startActivity(
                                        Intent(Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS).apply {
                                            data = Uri.parse("package:${context.packageName}")
                                        }
                                    )
                                } catch (_: Exception) {
                                }
                            }
                            .padding(horizontal = 14.dp, vertical = 7.dp)
                    )
                }
            }
        }

        Spacer(Modifier.height(8.dp))
    }
}

@Composable
private fun ActiveStreamCard(
    serverLabel: String,
    endpoint: String,
    isUsb: Boolean,
    onStop: () -> Unit,
    onServerDisconnected: (String?) -> Unit
) {
    val context = LocalContext.current
    var stats by remember { mutableStateOf(ClientStats()) }
    var hasEverRun by remember { mutableStateOf(false) }

    LaunchedEffect(endpoint) {
        delay(250)
        while (true) {
            if (!AudioClientService.isServiceRunning) {
                onServerDisconnected(null)
                break
            }
            val current = NativeAudioBridge.readStats()
            if (current.running) {
                hasEverRun = true
                stats = current
            } else if (hasEverRun) {
                val err = NativeAudioBridge.getLastError().ifBlank { "Server disconnected" }
                onServerDisconnected(err)
                break
            }
            delay(1000)
        }
    }

    FlatCard {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = serverLabel,
                    fontSize = 17.sp,
                    fontWeight = FontWeight.SemiBold,
                    color = AccentWhite
                )
                Spacer(Modifier.height(3.dp))
                Text(
                    text = endpoint,
                    fontSize = 13.sp,
                    color = TextMuted
                )
                Spacer(Modifier.height(1.dp))
                Text(
                    text = buildString {
                        append(if (isUsb) "USB" else "Wi-Fi")
                        if (stats.bitrateKbps > 0) append(" · ${stats.bitrateKbps} kbps")
                    },
                    fontSize = 12.sp,
                    color = TextMuted
                )
            }
            Box(
                modifier = Modifier
                    .clip(RoundedCornerShape(10.dp))
                    .background(AccentWhite)
                    .clickable(onClick = onStop)
                    .padding(horizontal = 18.dp, vertical = 9.dp)
            ) {
                Text(
                    text = "Stop",
                    fontSize = 13.sp,
                    fontWeight = FontWeight.SemiBold,
                    color = BgBlack,
                    maxLines = 1,
                    softWrap = false
                )
            }
        }

        Spacer(Modifier.height(14.dp))

        Row(modifier = Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            StatCell("RTT", "${"%.1f".format(stats.rttMs)} ms", Modifier.weight(1f))
            StatCell("Jitter", "${"%.1f".format(stats.jitterMs)} ms", Modifier.weight(1f))
            StatCell("Buffer", "${stats.bufferMs.roundToInt()} ms", Modifier.weight(1f))
        }
        Spacer(Modifier.height(8.dp))
        Row(modifier = Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            StatCell("Saved", "${stats.recoveredFrames}", Modifier.weight(1f))
            StatCell("PLC", "${stats.plcUsed}", Modifier.weight(1f))
            StatCell("XRuns", "${stats.underruns}", Modifier.weight(1f))
        }

        Spacer(Modifier.height(10.dp))
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically
        ) {
            Text(
                text = if (stats.connected) "Streaming active" else "Connecting...",
                fontSize = 11.sp,
                color = TextMuted,
                maxLines = 1
            )
            Text(
                text = "Copy Diagnostics",
                fontSize = 12.sp,
                fontWeight = FontWeight.Medium,
                color = AccentWhite,
                modifier = Modifier
                    .clickable {
                        val diag = NativeAudioBridge.getDiagnosticsText()
                        val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
                        cm?.setPrimaryClip(ClipData.newPlainText("AirWave Diagnostics", diag))
                        Toast.makeText(context, "Diagnostics copied", Toast.LENGTH_SHORT).show()
                    }
                    .padding(vertical = 2.dp),
                maxLines = 1,
                softWrap = false
            )
        }
    }
}

// Flat zero-elevation container to minimize GPU overdraw on Android
@Composable
private fun FlatCard(content: @Composable ColumnScope.() -> Unit) {
    Column(
        modifier = Modifier
            .fillMaxWidth()
            .background(SurfaceCard, CardShape)
            .border(1.dp, BorderColor, CardShape)
            .padding(16.dp),
        content = content
    )
}

@Composable
private fun StatCell(label: String, value: String, modifier: Modifier = Modifier) {
    Column(
        modifier = modifier
            .background(SurfaceInner, InnerShape)
            .padding(vertical = 10.dp, horizontal = 6.dp),
        horizontalAlignment = Alignment.CenterHorizontally
    ) {
        Text(
            text = value,
            fontSize = 14.sp,
            fontWeight = FontWeight.SemiBold,
            color = AccentWhite,
            maxLines = 1,
            softWrap = false
        )
        Spacer(Modifier.height(2.dp))
        Text(
            text = label,
            fontSize = 10.sp,
            color = TextMuted,
            maxLines = 1,
            softWrap = false
        )
    }
}
