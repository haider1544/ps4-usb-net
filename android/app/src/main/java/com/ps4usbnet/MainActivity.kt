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
import android.widget.Toast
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
            if (logs.length != lastLogLen) {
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
