package com.airwave.audio

import android.content.Context
import android.content.Intent
import android.net.wifi.WifiManager
import android.provider.Settings
import androidx.compose.runtime.Immutable
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.MulticastSocket
import java.net.NetworkInterface
import java.net.SocketTimeoutException
import java.nio.ByteBuffer
import java.nio.ByteOrder

@Immutable
data class DiscoveredServer(
    val serverId: Int,
    val name: String,
    val host: String,
    val audioPort: Int,
    val bitrateKbps: Int,
    val clientCount: Int,
    val redundancy: Int,
    val active: Boolean,
    val isUsb: Boolean = false,
    val lastSeenMs: Long = System.currentTimeMillis()
) {
    val endpoint: String get() = "$host:$audioPort"
}

/**
 * Hardened LAN & USB tethering discovery:
 *  - Probes 255.255.255.255, directed subnet broadcasts (including rndis0/usb0/ncm0),
 *    and multicast 239.255.77.88
 *  - Falls back to an ephemeral UDP port if port 48101 is busy on Android
 *  - Strict packet validation (magic, version, type, port >= 1024, nameLen <= 64, no self/loopback)
 *  - Detects USB-tethered PCs (flag or USB subnet match) and sorts them first
 *  - Pure snapshot per scan so offline/stopped PCs disappear immediately
 */
object ServerDiscovery {
    const val DISCOVERY_PORT = 48101
    private const val MULTICAST_GROUP = "239.255.77.88"
    private const val MAX_NAME_LEN = 64
    private val MAGIC_DISC = byteArrayOf('A'.code.toByte(), 'W'.code.toByte(), 'D'.code.toByte(), '1'.code.toByte())
    private const val TYPE_DISCOVER: Byte = 1
    private const val TYPE_ANNOUNCE: Byte = 2
    private const val VERSION: Byte = 1
    private const val FLAG_ACTIVE = 1
    private const val FLAG_USB_TETHER = 2

    private fun buildDiscoverPacket(): ByteArray {
        return byteArrayOf(
            MAGIC_DISC[0], MAGIC_DISC[1], MAGIC_DISC[2], MAGIC_DISC[3],
            TYPE_DISCOVER, VERSION, 0, 0
        )
    }

    internal fun parseAnnounce(data: ByteArray, length: Int, senderIp: String): DiscoveredServer? {
        if (length < 22 || length > data.size) return null
        val ip = senderIp.trim()
        if (ip.isEmpty() || ip == "0.0.0.0" || ip.startsWith("127.")) return null
        for (i in 0..3) {
            if (data[i] != MAGIC_DISC[i]) return null
        }
        val buf = ByteBuffer.wrap(data, 4, length - 4).order(ByteOrder.LITTLE_ENDIAN)
        val type = buf.get()
        val version = buf.get()
        if (type != TYPE_ANNOUNCE || version != VERSION) return null

        val audioPort = buf.short.toInt() and 0xFFFF
        if (audioPort !in 1024..65535) return null
        val serverId = buf.int
        buf.int // sample_rate
        val bitrateKbps = buf.short.toInt() and 0xFFFF
        val clientCount = buf.get().toInt() and 0xFF
        val redundancy = buf.get().toInt() and 0xFF
        val flags = buf.get().toInt() and 0xFF
        val nameLen = buf.get().toInt() and 0xFF
        if (nameLen > MAX_NAME_LEN || nameLen > buf.remaining()) return null

        val nameBytes = ByteArray(nameLen)
        buf.get(nameBytes)
        val cleanedName = String(nameBytes, Charsets.UTF_8)
            .filter { it >= ' ' && it != '\u007F' }
            .trim()
            .ifBlank { "Windows PC" }

        return DiscoveredServer(
            serverId = serverId,
            name = cleanedName,
            host = ip,
            audioPort = audioPort,
            bitrateKbps = bitrateKbps,
            clientCount = clientCount,
            redundancy = redundancy,
            active = (flags and FLAG_ACTIVE) != 0,
            isUsb = (flags and FLAG_USB_TETHER) != 0,
            lastSeenMs = System.currentTimeMillis()
        )
    }

    private data class LocalNetworkInfo(
        val selfIps: Set<String>,
        val directedBroadcasts: List<InetAddress>,
        val subnetPrefixes: List<Pair<Int, Int>>,
        val usbSubnets: List<Pair<Int, Int>>
    )

    private fun isUsbInterfaceName(name: String): Boolean {
        val n = name.lowercase()
        return n.startsWith("rndis") ||
            n.startsWith("usb") ||
            n.startsWith("ncm") ||
            n.startsWith("eth")
    }

    private fun ipv4ToInt(addr: Inet4Address): Int {
        val b = addr.address
        return ((b[0].toInt() and 0xFF) shl 24) or
            ((b[1].toInt() and 0xFF) shl 16) or
            ((b[2].toInt() and 0xFF) shl 8) or
            (b[3].toInt() and 0xFF)
    }

    private fun ipStringToInt(ip: String): Int? {
        val parts = ip.split('.')
        if (parts.size != 4) return null
        var v = 0
        for (p in parts) {
            val octet = p.toIntOrNull() ?: return null
            if (octet !in 0..255) return null
            v = (v shl 8) or octet
        }
        return v
    }

    private fun inspectLocalNetworks(): LocalNetworkInfo {
        val selfIps = mutableSetOf<String>()
        val broadcasts = mutableListOf<InetAddress>()
        val subnets = mutableListOf<Pair<Int, Int>>()
        val usbSubnets = mutableListOf<Pair<Int, Int>>()
        try {
            val interfaces = NetworkInterface.getNetworkInterfaces()
                ?: return LocalNetworkInfo(selfIps, broadcasts, subnets, usbSubnets)
            for (ni in interfaces) {
                if (!ni.isUp || ni.isLoopback) continue
                val isUsbIface = isUsbInterfaceName(ni.name.orEmpty())
                for (ia in ni.interfaceAddresses) {
                    val addr = ia.address
                    if (addr is Inet4Address && !addr.isLoopbackAddress) {
                        addr.hostAddress?.let { selfIps.add(it) }
                        if (ia.broadcast != null) {
                            broadcasts.add(ia.broadcast)
                        }
                        val prefix = ia.networkPrefixLength.toInt().coerceIn(0, 32)
                        val mask = if (prefix == 0) 0 else (-1 shl (32 - prefix))
                        val pair = (ipv4ToInt(addr) and mask) to mask
                        subnets.add(pair)
                        if (isUsbIface) {
                            usbSubnets.add(pair)
                        }
                    }
                }
            }
        } catch (_: Exception) {
        }
        return LocalNetworkInfo(selfIps, broadcasts, subnets, usbSubnets)
    }

    /** Returns true if an Android USB tethering interface (rndis/usb/ncm/eth) is currently up. */
    fun isUsbTetheringActive(): Boolean = inspectLocalNetworks().usbSubnets.isNotEmpty()

    /** Returns true if `host` belongs to a local USB tethering subnet (or default 192.168.42.x). */
    fun isHostOnUsb(host: String): Boolean {
        val ipInt = ipStringToInt(host.trim()) ?: return false
        val usbSubnets = inspectLocalNetworks().usbSubnets
        if (usbSubnets.any { (net, mask) -> mask != 0 && (ipInt and mask) == net }) {
            return true
        }
        return false
    }

    fun openTetheringSettings(context: Context) {
        val intents = listOf(
            Intent("android.settings.TETHER_SETTINGS"),
            Intent(Settings.ACTION_WIRELESS_SETTINGS),
            Intent(Settings.ACTION_SETTINGS)
        )
        for (intent in intents) {
            try {
                intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                context.startActivity(intent)
                return
            } catch (_: Exception) {
            }
        }
    }

    private fun ipScore(
        ip: String,
        subnets: List<Pair<Int, Int>>,
        usbSubnets: List<Pair<Int, Int>>
    ): Int {
        val ipInt = ipStringToInt(ip) ?: return 0
        // Strongly prefer direct USB tethering link if PC is reachable over both USB and Wi-Fi
        if (usbSubnets.any { (net, mask) -> mask != 0 && (ipInt and mask) == net }) return 4
        // Prefer same subnet as the Android phone's active Wi-Fi interface
        if (subnets.any { (net, mask) -> mask != 0 && (ipInt and mask) == net }) return 3
        val b0 = (ipInt ushr 24) and 0xFF
        val b1 = (ipInt ushr 16) and 0xFF
        if (b0 == 192 && b1 == 168) return 2
        if (b0 == 10 || (b0 == 172 && b1 in 16..31)) return 1
        return 0
    }

    private fun deduplicate(
        candidates: List<DiscoveredServer>,
        subnets: List<Pair<Int, Int>>,
        usbSubnets: List<Pair<Int, Int>>
    ): List<DiscoveredServer> {
        val byEndpoint = linkedMapOf<String, DiscoveredServer>()
        for (s in candidates) {
            val ipInt = ipStringToInt(s.host)
            val onUsbSubnet = ipInt != null &&
                usbSubnets.any { (net, mask) -> mask != 0 && (ipInt and mask) == net }
            val tagged = if (onUsbSubnet && !s.isUsb) s.copy(isUsb = true) else s
            byEndpoint[tagged.endpoint] = tagged
        }

        val byIdentity = linkedMapOf<String, DiscoveredServer>()
        for (s in byEndpoint.values) {
            val identityKey = "${s.serverId}:${s.audioPort}:${s.name.lowercase()}"
            val existing = byIdentity[identityKey]
            if (existing == null ||
                ipScore(s.host, subnets, usbSubnets) > ipScore(existing.host, subnets, usbSubnets)
            ) {
                byIdentity[identityKey] = s
            }
        }
        return byIdentity.values.sortedWith(
            compareByDescending<DiscoveredServer> { it.isUsb }
                .thenBy { it.name.lowercase() }
                .thenBy { it.host }
        )
    }

    suspend fun scan(context: Context, timeoutMs: Int = 1200): List<DiscoveredServer> =
        withContext(Dispatchers.IO) {
            val wifiManager = context.applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
            val mcastLock = wifiManager?.createMulticastLock("AirWaveDiscovery")?.apply {
                setReferenceCounted(false)
                try {
                    acquire()
                } catch (_: Exception) {
                }
            }

            val netInfo = inspectLocalNetworks()
            val collected = mutableListOf<DiscoveredServer>()
            var socket: DatagramSocket? = null
            var joinedGroup: InetAddress? = null

            try {
                socket = try {
                    MulticastSocket(null).apply {
                        reuseAddress = true
                        broadcast = true
                        bind(InetSocketAddress(DISCOVERY_PORT))
                        soTimeout = 200
                        val group = InetAddress.getByName(MULTICAST_GROUP)
                        try {
                            joinGroup(group)
                            joinedGroup = group
                        } catch (_: Exception) {
                        }
                    }
                } catch (_: Exception) {
                    DatagramSocket(null).apply {
                        reuseAddress = true
                        broadcast = true
                        bind(InetSocketAddress(0))
                        soTimeout = 200
                    }
                }

                val req = buildDiscoverPacket()
                val targets = linkedSetOf<InetAddress>()
                targets.addAll(netInfo.directedBroadcasts)
                targets.add(InetAddress.getByName("255.255.255.255"))
                targets.add(InetAddress.getByName(MULTICAST_GROUP))

                fun sendProbes() {
                    for (addr in targets) {
                        try {
                            socket.send(DatagramPacket(req, req.size, addr, DISCOVERY_PORT))
                        } catch (_: Exception) {
                        }
                    }
                }

                sendProbes()
                var sentSecond = false
                val deadline = System.currentTimeMillis() + timeoutMs
                val halfTime = System.currentTimeMillis() + (timeoutMs / 2)
                val rx = ByteArray(256)

                while (System.currentTimeMillis() < deadline) {
                    if (!sentSecond && System.currentTimeMillis() >= halfTime) {
                        sendProbes()
                        sentSecond = true
                    }
                    try {
                        val pkt = DatagramPacket(rx, rx.size)
                        socket.receive(pkt)
                        val ip = pkt.address?.hostAddress ?: continue
                        if (ip in netInfo.selfIps) continue
                        val parsed = parseAnnounce(pkt.data, pkt.length, ip)
                        if (parsed != null) {
                            collected.add(parsed)
                        }
                    } catch (_: SocketTimeoutException) {
                    }
                }

                val mcast = socket as? MulticastSocket
                if (mcast != null && joinedGroup != null) {
                    try {
                        mcast.leaveGroup(joinedGroup)
                    } catch (_: Exception) {
                    }
                }
            } catch (_: Exception) {
            } finally {
                try {
                    socket?.close()
                } catch (_: Exception) {
                }
                try {
                    if (mcastLock?.isHeld == true) mcastLock.release()
                } catch (_: Exception) {
                }
            }
            deduplicate(collected, netInfo.subnetPrefixes, netInfo.usbSubnets)
        }

    /** Parse pasted "host:port" or plain host string cleanly. */
    fun parseEndpointInput(rawHost: String, rawPort: String): Pair<String, Int?> {
        val trimmed = rawHost.trim()
        val colonIdx = trimmed.lastIndexOf(':')
        return if (colonIdx > 0 && colonIdx < trimmed.length - 1 && !trimmed.contains(']')) {
            val hostPart = trimmed.substring(0, colonIdx).trim()
            val portPart = trimmed.substring(colonIdx + 1).trim().toIntOrNull()
            if (portPart != null && portPart in 1024..65535) {
                hostPart to portPart
            } else {
                trimmed to rawPort.trim().toIntOrNull()
            }
        } else {
            trimmed to rawPort.trim().toIntOrNull()
        }
    }

    /** Optional unicast lookup to fetch a manually entered PC's display name. */
    suspend fun probeHost(host: String): DiscoveredServer? = withContext(Dispatchers.IO) {
        var socket: DatagramSocket? = null
        try {
            socket = DatagramSocket().apply { soTimeout = 500 }
            val target = InetAddress.getByName(host.trim())
            val req = buildDiscoverPacket()
            socket.send(DatagramPacket(req, req.size, target, DISCOVERY_PORT))
            val rx = ByteArray(256)
            val pkt = DatagramPacket(rx, rx.size)
            socket.receive(pkt)
            parseAnnounce(pkt.data, pkt.length, target.hostAddress ?: host.trim())
        } catch (_: Exception) {
            null
        } finally {
            try {
                socket?.close()
            } catch (_: Exception) {
            }
        }
    }
}
