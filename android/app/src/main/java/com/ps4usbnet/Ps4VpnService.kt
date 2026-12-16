package com.ps4usbnet

import android.app.NotificationChannel
import android.app.NotificationManager
import android.content.Intent
import android.net.VpnService
import android.os.ParcelFileDescriptor
import androidx.core.app.NotificationCompat
import java.io.DataInputStream
import java.io.FileInputStream
import java.io.FileOutputStream
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.atomic.AtomicBoolean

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
            .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
            .build()
        startForeground(1, notif)
    }

    private fun setupVpnAndListen() {
        tunFd = Builder()
            .setSession("PS4 USB Net")
            .addAddress("10.0.2.2", 32)
            .addRoute("0.0.0.0", 0)
            .addDnsServer("8.8.8.8")
            .addDnsServer("1.1.1.1")
            .setMtu(1500)
            .addDisallowedApplication(packageName)
            .establish() ?: return

        workerThread = Thread {
            try {
                serverSocket = ServerSocket().apply {
                    reuseAddress = true
                    bind(InetSocketAddress(InetAddress.getByName("127.0.0.1"), PORT), 4)
                }
                while (running.get()) {
                    val client = serverSocket?.accept() ?: break
                    client.tcpNoDelay = true
                    clientSocket = client
                    handleClient(client)
                }
            } catch (_: Exception) {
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
            try {
                while (running.get()) {
                    val n = tunIn.read(buf)
                    if (n <= 0) break
                    synchronized(sockOut) {
                        sockOut.write((n ushr 8) and 0xFF)
                        sockOut.write(n and 0xFF)
                        sockOut.write(buf, 0, n)
                        sockOut.flush()
                    }
                }
            } catch (_: Exception) {}
        }.apply { start() }

        try {
            while (running.get()) {
                val len = sockIn.readUnsignedShort()
                if (len <= 0 || len > 2048) break
                val pkt = ByteArray(len)
                sockIn.readFully(pkt)
                tunOut.write(pkt)
            }
        } catch (_: Exception) {
        } finally {
            try { sock.close() } catch (_: Exception) {}
            clientSocket = null
            reader.interrupt()
        }
    }

    private fun stopVpn() {
        running.set(false)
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
