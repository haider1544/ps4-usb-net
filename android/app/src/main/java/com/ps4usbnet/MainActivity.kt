package com.ps4usbnet

import android.content.Intent
import android.net.VpnService
import android.os.Bundle
import android.widget.Button
import android.widget.TextView
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity

class MainActivity : AppCompatActivity() {
    private lateinit var statusText: TextView
    private var running = false

    private val vpnLauncher = registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { res ->
        if (res.resultCode == RESULT_OK) startVpn()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        statusText = findViewById(R.id.statusText)
        val btn = findViewById<Button>(R.id.toggleBtn)
        btn.setOnClickListener {
            if (!running) {
                val prep = VpnService.prepare(this)
                if (prep != null) vpnLauncher.launch(prep) else startVpn()
            } else {
                startService(Intent(this, Ps4VpnService::class.java).apply { action = Ps4VpnService.ACTION_STOP })
                running = false
                statusText.text = "PS4 USB Net: Stopped"
                btn.text = "Start USB Tether"
            }
        }
    }

    private fun startVpn() {
        startForegroundService(Intent(this, Ps4VpnService::class.java).apply { action = Ps4VpnService.ACTION_START })
        running = true
        statusText.text = "PS4 USB Net: Listening on ADB"
        findViewById<Button>(R.id.toggleBtn).text = "Stop USB Tether"
    }
}
