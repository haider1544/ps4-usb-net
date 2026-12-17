package com.ps4usbnet

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Intent
import android.graphics.Color
import android.net.VpnService
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.widget.Button
import android.widget.ScrollView
import android.widget.TextView
import android.widget.EditText
import android.widget.Toast
import java.net.HttpURLConnection
import java.io.File
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.URL
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import java.util.Locale

class MainActivity : AppCompatActivity() {
    private lateinit var statusText: TextView
    private lateinit var rxText: TextView
    private lateinit var txText: TextView
    private lateinit var toggleBtn: Button
    private lateinit var logText: TextView
    private lateinit var logScroll: ScrollView
    private var lastLogLen = -1
    private val handler = Handler(Looper.getMainLooper())

    private val vpnLauncher = registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { res ->
        if (res.resultCode == RESULT_OK) startVpn()
    }

    private val uiTick = object : Runnable {
        override fun run() {
            val running = TunnelStats.running
            val st = TunnelStats.state
            statusText.text = "● $st"
            statusText.setTextColor(
                when {
                    st.startsWith("Connected") -> Color.parseColor("#34D399")
                    st.startsWith("Error") -> Color.parseColor("#F87171")
                    running -> Color.parseColor("#38BDF8")
                    else -> Color.parseColor("#94A3B8")
                }
            )
            toggleBtn.text = if (running) "STOP USB TETHER" else "START USB TETHER"
            toggleBtn.setBackgroundColor(Color.parseColor(if (running) "#EF4444" else "#00E5FF"))
            toggleBtn.setTextColor(Color.parseColor(if (running) "#FFFFFF" else "#0B1220"))
            rxText.text = "${fmtBytes(TunnelStats.rxBytes.get())} (${TunnelStats.rxPkts.get()} pkts)"
            txText.text = "${fmtBytes(TunnelStats.txBytes.get())} (${TunnelStats.txPkts.get()} pkts)"
            val logs = TunnelStats.getLogs()
            if (logs.length != lastLogLen || logText.text.toString() != (if (logs.isEmpty()) "Ready." else logs)) {
                lastLogLen = logs.length
                logText.text = if (logs.isEmpty()) "Ready." else logs
                logScroll.post { logScroll.fullScroll(ScrollView.FOCUS_DOWN) }
            }
            handler.postDelayed(this, 400)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        statusText = findViewById(R.id.statusText)
        rxText = findViewById(R.id.rxText)
        txText = findViewById(R.id.txText)
        toggleBtn = findViewById(R.id.toggleBtn)
        logText = findViewById(R.id.logText)
        logScroll = findViewById(R.id.logScroll)
        toggleBtn.setOnClickListener {
            if (!TunnelStats.running) {
                val prep = VpnService.prepare(this)
                if (prep != null) vpnLauncher.launch(prep) else startVpn()
            } else {
                startService(Intent(this, Ps4VpnService::class.java).apply { action = Ps4VpnService.ACTION_STOP })
            }
        }
        findViewById<Button>(R.id.copyBtn).setOnClickListener {
            val cm = getSystemService(ClipboardManager::class.java)
            cm.setPrimaryClip(ClipData.newPlainText("PS4 USB Net Logs", TunnelStats.getLogs()))
            Toast.makeText(this, "Logs copied", Toast.LENGTH_SHORT).show()
        }
        val ipInput = findViewById<EditText>(R.id.ps4IpInput)
        val updBtn = findViewById<Button>(R.id.updatePs4Btn)
        updBtn.setOnClickListener {
            val ip = ipInput.text.toString().trim()
            if (ip.isEmpty()) return@setOnClickListener
            updBtn.isEnabled = false
            Thread {
                var srv: ServerSocket? = null
                try {
                    val pkgFile = File(cacheDir, "PS4USBNet.pkg")
                    TunnelStats.log("Downloading latest PS4USBNet.pkg...")
                    val dl = URL("https://github.com/haider1544/ps4-usb-net/releases/download/latest/PS4USBNet.pkg").openConnection() as HttpURLConnection
                    dl.instanceFollowRedirects = true
                    dl.connectTimeout = 10000
                    dl.readTimeout = 30000
                    dl.inputStream.use { inp -> pkgFile.outputStream().use { out -> inp.copyTo(out) } }
                    TunnelStats.log("Downloaded ${pkgFile.length() / 1024} KB")

                    val phoneIp = DatagramSocket().use { ds ->
                        ds.connect(InetAddress.getByName(ip), 12800)
                        ds.localAddress.hostAddress ?: "127.0.0.1"
                    }
                    srv = ServerSocket().apply {
                        reuseAddress = true
                        bind(InetSocketAddress(18899))
                        soTimeout = 60000
                    }
                    val activeSrv = srv
                    Thread {
                        try {
                            while (!activeSrv.isClosed) {
                                val c = activeSrv.accept()
                                Thread {
                                    try {
                                        val r = c.getInputStream().bufferedReader()
                                        val first = r.readLine() ?: ""
                                        while (true) { val l = r.readLine(); if (l.isNullOrEmpty()) break }
                                        val hdr = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: ${pkgFile.length()}\r\nConnection: close\r\n\r\n"
                                        val out = c.getOutputStream()
                                        out.write(hdr.toByteArray())
                                        if (!first.startsWith("HEAD")) {
                                            pkgFile.inputStream().use { it.copyTo(out) }
                                            TunnelStats.log("Sent PKG to PS4!")
                                        }
                                        out.flush()
                                    } catch (_: Exception) {} finally { try { c.close() } catch (_: Exception) {} }
                                }.start()
                            }
                        } catch (_: Exception) {} finally { try { activeSrv.close() } catch (_: Exception) {} }
                    }.start()

                    val localUrl = "http://$phoneIp:18899/PS4USBNet.pkg"
                    TunnelStats.log("Installing via RPI from $localUrl")
                    val conn = URL("http://$ip:12800/api/install").openConnection() as HttpURLConnection
                    conn.requestMethod = "POST"
                    conn.setRequestProperty("Content-Type", "application/json")
                    conn.connectTimeout = 5000
                    conn.readTimeout = 10000
                    conn.doOutput = true
                    val body = """{"type":"direct","packages":["$localUrl"]}"""
                    conn.outputStream.use { it.write(body.toByteArray()) }
                    val code = conn.responseCode
                    val resp = (if (code in 200..299) conn.inputStream else conn.errorStream)?.bufferedReader()?.readText() ?: ""
                    TunnelStats.log("RPI HTTP $code: $resp")
                } catch (e: Exception) {
                    TunnelStats.log("Update error: ${e.message}")
                } finally {
                    try { srv?.close() } catch (_: Exception) {}
                    runOnUiThread { updBtn.isEnabled = true }
                }
            }.start()
        }

        findViewById<Button>(R.id.clearBtn).setOnClickListener {
            TunnelStats.clearLogs()
            lastLogLen = -1
        }
    }

    override fun onResume() { super.onResume(); handler.post(uiTick) }
    override fun onPause() { handler.removeCallbacks(uiTick); super.onPause() }
    private fun startVpn() {
        startForegroundService(Intent(this, Ps4VpnService::class.java).apply { action = Ps4VpnService.ACTION_START })
    }
    private fun fmtBytes(b: Long): String = when {
        b >= 1024L * 1024L -> String.format(Locale.US, "%.2f MB", b / (1024.0 * 1024.0))
        b >= 1024L -> String.format(Locale.US, "%.1f KB", b / 1024.0)
        else -> "$b B"
    }
}
