package com.ps4usbnet

import android.app.NotificationChannel
import android.app.NotificationManager
import android.content.Intent
import android.os.PowerManager
import android.net.VpnService
import java.io.File
import hev.htproxy.TProxyService
import android.os.ParcelFileDescriptor
import androidx.core.app.NotificationCompat
import java.io.DataInputStream
import java.io.OutputStream
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

object TunnelStats {
    @Volatile var state: String = "Stopped"
    @Volatile var running: Boolean = false
    val rxBytes = AtomicLong(0)
    val txBytes = AtomicLong(0)
    val rxPkts = AtomicLong(0)
    val txPkts = AtomicLong(0)
    private val logs = ArrayDeque<String>()
    private val fmt = SimpleDateFormat("HH:mm:ss", Locale.US)

    fun log(msg: String) {
        synchronized(logs) {
            val line = "[${fmt.format(Date())}] $msg"
            logs.addLast(line)
            while (logs.size > 200) logs.removeFirst()
        }
    }

    fun getLogs(): String = synchronized(logs) { logs.joinToString("\n") }
    fun clearLogs() = synchronized(logs) { logs.clear() }
    fun resetCounters() {
        rxBytes.set(0); txBytes.set(0); rxPkts.set(0); txPkts.set(0)
    }
}

class Ps4VpnService : VpnService() {
    companion object {
        const val ACTION_START = "com.ps4usbnet.START"
        const val ACTION_STOP = "com.ps4usbnet.STOP"
        const val PORT = 31416
        const val SOCKS_PORT = 1080
        private const val CMD_OPEN = 1
        private const val CMD_DATA = 2
        private const val CMD_CLOSE = 3
    }

    private val running = AtomicBoolean(false)
    private val nextChanId = AtomicInteger(1)
    private val channels = ConcurrentHashMap<Int, Socket>()
    private val usbSessionLock = Any()
    private var usbServer: ServerSocket? = null
    private var socksServer: ServerSocket? = null
    private var tunPfd: ParcelFileDescriptor? = null
    @Volatile private var usbSocket: Socket? = null
    @Volatile private var usbOut: OutputStream? = null
    private val usbWriteLock = Any()
    private val txQueue = LinkedBlockingQueue<ByteArray>(512)
    private var wakeLock: PowerManager.WakeLock? = null
    private val firstTx = AtomicBoolean(false)
    private val firstRx = AtomicBoolean(false)

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            stopBridge()
            return START_NOT_STICKY
        }
        if (running.compareAndSet(false, true)) {
            TunnelStats.running = true
            TunnelStats.resetCounters()
            firstTx.set(false); firstRx.set(false)
            TunnelStats.state = "Listening on 127.0.0.1:$PORT"
            TunnelStats.log("Starting USB SOCKS5 bridge...")
            startForegroundNotif()
            try { wakeLock = (getSystemService(POWER_SERVICE) as PowerManager).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "PS4UsbNet:Bridge").apply { setReferenceCounted(false); acquire(10 * 60 * 60 * 1000L) } } catch (_: Exception) {}
            startServers()
        }
        return START_STICKY
    }

    private fun startForegroundNotif() {
        val chId = "ps4_usb_net"
        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(NotificationChannel(chId, "PS4 USB Net", NotificationManager.IMPORTANCE_LOW))
        val notif = NotificationCompat.Builder(this, chId)
            .setContentTitle("PS4 USB Net")
            .setContentText("USB SOCKS5 bridge on 127.0.0.1:$SOCKS_PORT")
            .setSmallIcon(R.mipmap.ic_launcher)
            .build()
        startForeground(1, notif)
    }

    private fun sendFrame(chanId: Int, cmd: Int, session: Socket, data: ByteArray? = null, len: Int = 0) {
        synchronized(usbSessionLock) {
            if (usbSocket !== session || usbOut == null || !running.get()) return
            val pkt = ByteArray(5 + len)
            pkt[0] = ((chanId ushr 8) and 0xFF).toByte()
            pkt[1] = (chanId and 0xFF).toByte()
            pkt[2] = cmd.toByte()
            pkt[3] = ((len ushr 8) and 0xFF).toByte()
            pkt[4] = (len and 0xFF).toByte()
            if (len > 0 && data != null) System.arraycopy(data, 0, pkt, 5, len)
            if (!txQueue.offer(pkt)) return
            if (cmd == CMD_DATA && len > 0) {
                TunnelStats.txBytes.addAndGet(len.toLong())
                TunnelStats.txPkts.incrementAndGet()
                if (firstTx.compareAndSet(false, true)) TunnelStats.log("First USB TX: $len B")
            }
        }
    }

    private fun resetUsbSession(session: Socket?): Boolean = synchronized(usbSessionLock) {
        if (session != null && usbSocket !== session) return@synchronized false
        usbOut = null
        usbSocket = null
        txQueue.clear()
        channels.values.forEach { try { it.close() } catch (_: Exception) {} }
        channels.clear()
        true
    }

    private fun startServers() {
        Thread {
            try {
                usbServer = ServerSocket().apply {
                    reuseAddress = true
                    bind(InetSocketAddress(InetAddress.getByName("127.0.0.1"), PORT), 4)
                }
                TunnelStats.log("Waiting for PS4 ADB on 127.0.0.1:$PORT")
                while (running.get()) {
                    val c = usbServer?.accept() ?: break
                    c.tcpNoDelay = true
                    val out = c.getOutputStream()
                    synchronized(usbSessionLock) {
                        channels.values.forEach { try { it.close() } catch (_: Exception) {} }
                        channels.clear()
                        txQueue.clear()
                        usbSocket = c
                        usbOut = out
                    }
                    TunnelStats.state = "Connected (SOCKS5 :$SOCKS_PORT)"
                    TunnelStats.log("PS4 connected from ${c.remoteSocketAddress}")
                    val writer = Thread {
                        try {
                            val out = c.getOutputStream()
                            while (running.get() && usbSocket === c) {
                                val pkt = txQueue.poll(100, TimeUnit.MILLISECONDS) ?: continue
                                out.write(pkt)
                                out.flush()
                            }
                        } catch (_: Exception) {
                            try { c.close() } catch (_: Exception) {}
                        }
                    }
                    writer.start()
                    handlePs4(c)
                    writer.interrupt()
                }
            } catch (e: Exception) {
                if (running.get()) TunnelStats.log("USB server error: ${e.message}")
            }
        }.start()

        Thread {
            try {
                socksServer = ServerSocket().apply {
                    reuseAddress = true
                    bind(InetSocketAddress(InetAddress.getByName("127.0.0.1"), SOCKS_PORT), 32)
                }
                TunnelStats.log("Local SOCKS5 listening on 127.0.0.1:$SOCKS_PORT")
                startTun2Socks()
                while (running.get()) {
                    val local = socksServer?.accept() ?: break
                    local.tcpNoDelay = true
                    if (usbOut == null) {
                        local.close()
                        continue
                    }
                    handleLocalClient(local)
                }
            } catch (e: Exception) {
                if (running.get()) TunnelStats.log("SOCKS5 server error: ${e.message}")
            }
        }.start()
    }

    private fun handlePs4(sock: Socket) {
        val inp = DataInputStream(sock.getInputStream())
        val buf = ByteArray(16384)
        try {
            while (running.get()) {
                val chanId = inp.readUnsignedShort()
                val cmd = inp.readUnsignedByte()
                val len = inp.readUnsignedShort()
                if (len > buf.size) {
                    TunnelStats.log("ERROR bad mux len=$len")
                    break
                }
                if (len > 0) inp.readFully(buf, 0, len)
                when (cmd) {
                    CMD_DATA -> {
                        val ls = channels[chanId]
                        if (ls != null) {
                            try {
                                ls.getOutputStream().write(buf, 0, len)
                                ls.getOutputStream().flush()
                                TunnelStats.rxBytes.addAndGet(len.toLong())
                                TunnelStats.rxPkts.incrementAndGet()
                                if (firstRx.compareAndSet(false, true)) TunnelStats.log("First USB RX: $len B")
                            } catch (_: Exception) {
                                channels.remove(chanId)?.close()
                                try { sendFrame(chanId, CMD_CLOSE, sock) } catch (_: Exception) {}
                            }
                        }
                    }
                    CMD_CLOSE -> channels.remove(chanId)?.let { try { it.close() } catch (_: Exception) {} }
                }
            }
        } catch (e: Exception) {
            if (running.get()) TunnelStats.log("PS4 RX end: ${e.message}")
        } finally {
            val reset = resetUsbSession(sock)
            try { sock.close() } catch (_: Exception) {}
            if (running.get() && reset) {
                TunnelStats.state = "Listening on 127.0.0.1:$PORT"
                TunnelStats.log("PS4 disconnected, waiting...")
            }
        }
    }

    private fun handleLocalClient(local: Socket) {
        val session = usbSocket
        if (session == null) {
            local.close()
            return
        }
        var id = nextChanId.getAndIncrement() and 0xFFFF
        if (id == 0) id = nextChanId.getAndIncrement() and 0xFFFF
        val registered = synchronized(usbSessionLock) {
            if (usbSocket !== session || !running.get()) false
            else {
                channels[id] = local
                true
            }
        }
        if (!registered) {
            local.close()
            return
        }
        Thread {
            val buf = ByteArray(4096)
            try {
                sendFrame(id, CMD_OPEN, session)
                val lin = local.getInputStream()
                while (running.get() && usbSocket === session) {
                    val n = lin.read(buf)
                    if (n <= 0) break
                    sendFrame(id, CMD_DATA, session, buf, n)
                }
            } catch (_: Exception) {
            } finally {
                channels.remove(id, local)
                try { sendFrame(id, CMD_CLOSE, session) } catch (_: Exception) {}
                try { local.close() } catch (_: Exception) {}
            }
        }.start()
    }

    private fun stopBridge() {
        stopTun2Socks()
        running.set(false)
        TunnelStats.running = false
        TunnelStats.state = "Stopped"
        TunnelStats.log("Bridge stopped")
        val session = usbSocket
        resetUsbSession(session)
        try { session?.close() } catch (_: Exception) {}
        try { usbServer?.close() } catch (_: Exception) {}
        try { socksServer?.close() } catch (_: Exception) {}
        try { wakeLock?.release() } catch (_: Exception) {}
        wakeLock = null
        stopForeground(STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    private fun startTun2Socks() {
        if (tunPfd != null) return
        try {
            val cfg = File(cacheDir, "hev-socks5.yml")
            cfg.writeText(
                """
                tunnel:
                  name: tun0
                  mtu: 1500
                  multi-queue: false
                  ipv4: 198.18.0.1
                socks5:
                  port: $SOCKS_PORT
                  address: 127.0.0.1
                  udp: 'tcp'
                mapdns:
                  address: 198.18.0.2
                  port: 53
                  network: 198.18.0.0
                  netmask: 255.254.0.0
                  cache-size: 10000
                misc:
                  task-stack-size: 81920
                  tcp-buffer-size: 65536
                  max-session-count: 1024
                  connect-timeout: 10000
                  read-write-timeout: 300000
                  log-level: warn
                """.trimIndent()
            )
            val pfd = Builder()
                .setSession("PS4 USB Net")
                .setMtu(1500)
                .addAddress("198.18.0.1", 30)
                .addRoute("0.0.0.0", 0)
                .addDnsServer("198.18.0.2")
                .addAllowedApplication("com.android.chrome")
                .establish()
            if (pfd == null) {
                TunnelStats.log("VPN establish returned null (allow VPN permission)")
                return
            }
            tunPfd = pfd
            val ok = TProxyService.TProxyStartService(cfg.absolutePath, pfd.fd)
            TunnelStats.log(if (ok) "tun2socks VPN started (no Super Proxy!)" else "tun2socks start returned false")
        } catch (e: Exception) {
            TunnelStats.log("tun2socks err: ${e.message}")
            stopTun2Socks()
        }
    }

    private fun stopTun2Socks() {
        try { TProxyService.TProxyStopService() } catch (_: Exception) {}
        try { tunPfd?.close() } catch (_: Exception) {}
        tunPfd = null
    }

    override fun onDestroy() {
        stopBridge()
        super.onDestroy()
    }
}
