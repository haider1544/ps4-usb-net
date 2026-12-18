package com.ps4usbnet

import android.app.NotificationChannel
import android.app.NotificationManager
import android.content.Intent
import android.net.IpPrefix
import android.net.VpnService
import android.os.Build
import android.os.ParcelFileDescriptor
import androidx.core.app.NotificationCompat
import java.io.DataInputStream
import java.io.FileInputStream
import java.io.FileOutputStream
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean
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
        rxBytes.set(0)
        txBytes.set(0)
        rxPkts.set(0)
        txPkts.set(0)
    }
}

class Ps4VpnService : VpnService() {
    companion object {
        const val ACTION_START = "com.ps4usbnet.START"
        const val ACTION_STOP = "com.ps4usbnet.STOP"
        const val PORT = 31416
    }

    private val running = AtomicBoolean(false)
    private var tunFd: ParcelFileDescriptor? = null
    private var serverSocket: ServerSocket? = null
    @Volatile private var clientSocket: Socket? = null
    private var workerThread: Thread? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            stopVpn()
            return START_NOT_STICKY
        }
        if (running.compareAndSet(false, true)) {
            TunnelStats.running = true
            TunnelStats.resetCounters()
            TunnelStats.state = "Listening on 127.0.0.1:$PORT"
            TunnelStats.log("Starting VPN tunnel service...")
            startForegroundNotif()
            setupVpnAndListen()
        }
        return START_STICKY
    }

    private fun startForegroundNotif() {
        val chId = "ps4_usb_net"
        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(NotificationChannel(chId, "PS4 USB Net", NotificationManager.IMPORTANCE_LOW))
        val notif = NotificationCompat.Builder(this, chId)
            .setContentTitle("PS4 USB Net")
            .setContentText("Sharing PS4 internet over USB")
            .setSmallIcon(R.mipmap.ic_launcher)
            .build()
        startForeground(1, notif)
    }

    private fun setupVpnAndListen() {
        try {
            val builder = Builder()
                .setSession("PS4 USB Net")
                .addAddress("10.0.2.2", 32)
                .addRoute("0.0.0.0", 0)
                .addDnsServer("8.8.8.8")
                .addDnsServer("1.1.1.1")
                .setMtu(1500)
                .apply { if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) setMetered(false) }
                .addDisallowedApplication(packageName)

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                listOf("192.168.0.0" to 16, "10.0.0.0" to 8, "172.16.0.0" to 12).forEach { (ip, len) ->
                    builder.excludeRoute(IpPrefix(InetAddress.getByName(ip), len))
                }
                TunnelStats.log("LAN bypass enabled (192.168/16, 10/8, 172.16/12)")
            }

            tunFd = builder.establish()
            if (tunFd == null) {
                TunnelStats.state = "Error: VPN establish failed"
                TunnelStats.log("ERROR: VpnService.Builder.establish() returned null")
                stopVpn()
                return
            }
            TunnelStats.log("TUN interface up (10.0.2.2/32, MTU 1500)")
        } catch (e: Exception) {
            TunnelStats.state = "Error: ${e.message}"
            TunnelStats.log("ERROR setupVpn: ${e.message}")
            stopVpn()
            return
        }

        workerThread = Thread {
            try {
                serverSocket = ServerSocket().apply {
                    reuseAddress = true
                    bind(InetSocketAddress(InetAddress.getByName("127.0.0.1"), PORT), 4)
                }
                TunnelStats.log("Listening on 127.0.0.1:$PORT (waiting for PS4 ADB)")
                while (running.get()) {
                    val client = serverSocket?.accept() ?: break
                    client.tcpNoDelay = true
                    clientSocket = client
                    TunnelStats.state = "Connected to PS4"
                    TunnelStats.log("PS4 connected from ${client.remoteSocketAddress}")
                    handleClient(client)
                }
            } catch (e: Exception) {
                if (running.get()) TunnelStats.log("ERROR server: ${e.message}")
            }
        }.apply { start() }
    }

    private fun handleClient(sock: Socket) {
        val fd = tunFd?.fileDescriptor ?: return
        val tunIn = FileInputStream(fd)
        val tunOut = FileOutputStream(fd)
        val sockIn = DataInputStream(sock.getInputStream())
        val sockOut = sock.getOutputStream()

        val reader = Thread {
            val buf = ByteArray(2048)
            val frame = ByteArray(2050)
            try {
                while (running.get()) {
                    val n = tunIn.read(buf)
                    if (n <= 0) break
                    frame[0] = ((n ushr 8) and 0xFF).toByte()
                    frame[1] = (n and 0xFF).toByte()
                    System.arraycopy(buf, 0, frame, 2, n)
                    synchronized(sockOut) {
                        sockOut.write(frame, 0, n + 2)
                        sockOut.flush()
                    }
                    TunnelStats.txBytes.addAndGet(n.toLong())
                    if (TunnelStats.txPkts.incrementAndGet() == 1L) TunnelStats.log("First TUN TX: $n B")
                }
            } catch (e: Exception) {
                if (running.get()) TunnelStats.log("TX end: ${e.message}")
            }
        }.apply { start() }

        val rxBuf = ByteArray(2048)
        try {
            while (running.get()) {
                val len = sockIn.readUnsignedShort()
                if (len <= 0 || len > rxBuf.size) {
                    TunnelStats.log("ERROR bad frame len=$len")
                    break
                }
                sockIn.readFully(rxBuf, 0, len)
                tunOut.write(rxBuf, 0, len)
                TunnelStats.rxBytes.addAndGet(len.toLong())
                if (TunnelStats.rxPkts.incrementAndGet() == 1L) TunnelStats.log("First TUN RX: $len B")
            }
        } catch (e: Exception) {
            if (running.get()) TunnelStats.log("RX end: ${e.message}")
        } finally {
            try { sockIn.close() } catch (_: Exception) {}
            try { sockOut.close() } catch (_: Exception) {}
            try { sock.close() } catch (_: Exception) {}
            clientSocket = null
            reader.interrupt()
            if (running.get()) {
                TunnelStats.state = "Listening on 127.0.0.1:$PORT"
                TunnelStats.log("PS4 disconnected, waiting for reconnect...")
            }
        }
    }

    private fun stopVpn() {
        running.set(false)
        TunnelStats.running = false
        TunnelStats.state = "Stopped"
        TunnelStats.log("VPN stopped")
        try { clientSocket?.close() } catch (_: Exception) {}
        try { serverSocket?.close() } catch (_: Exception) {}
        try { tunFd?.close() } catch (_: Exception) {}
        workerThread?.interrupt()
        stopForeground(STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    override fun onDestroy() {
        stopVpn()
        super.onDestroy()
    }
}
