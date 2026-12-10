package me.magnum.melonds.ui.emulator

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.widget.Toast
import androidx.core.content.ContextCompat
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.concurrent.thread

internal class UsbDsRadio(context: Context) {
    private val app = context.applicationContext
    private val usb = app.getSystemService(UsbManager::class.java)
    private val handler = Handler(Looper.getMainLooper())
    private val permissionAction = "${app.packageName}.DS_LINK_USB_PERMISSION"
    private var device: UsbDevice? = null
    private var registered = false
    private var disposed = false
    private var workerRunning = false

    private external fun nativePrepare()
    private external fun nativeRun(fd: Int, firmware: ByteArray): String
    private external fun nativeStop()
    private external fun nativeRelease()

    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            val selected = device ?: return
            if (intent.action == permissionAction) {
                if (usb?.hasPermission(selected) == true) {
                    open(selected)
                } else {
                    toast("DS Link USB permission was denied")
                }
            } else if (intent.action == UsbManager.ACTION_USB_DEVICE_DETACHED &&
                usb?.deviceList?.containsKey(selected.deviceName) != true && workerRunning
            ) {
                nativeStop()
                toast("DS Link USB adapter disconnected")
            }
        }
    }

    fun start() {
        val manager = usb ?: return
        val selected = manager.deviceList.values.firstOrNull {
            it.vendorId == 0x2357 && (it.productId == 0x0115 || it.productId == 0x012d)
        } ?: run {
            toast("Connect the Archer T4U v3 or T3U before opening the game for USB DS Link")
            return
        }
        device = selected
        val filter = IntentFilter(permissionAction).apply {
            addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
        }
        ContextCompat.registerReceiver(app, receiver, filter, ContextCompat.RECEIVER_NOT_EXPORTED)
        registered = true
        if (manager.hasPermission(selected)) {
            open(selected)
        } else {
            val callback = Intent(permissionAction).setPackage(app.packageName)
            val pending = PendingIntent.getBroadcast(
                app, 0, callback, PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_ONE_SHOT,
            )
            manager.requestPermission(selected, pending)
        }
    }

    private fun open(selected: UsbDevice) {
        if (disposed || workerRunning) return
        val manager = usb ?: return
        val radio = (0 until selected.interfaceCount).map(selected::getInterface).firstOrNull { iface ->
            val bulkEndpoints = (0 until iface.endpointCount).map(iface::getEndpoint)
                .filter { it.type == UsbConstants.USB_ENDPOINT_XFER_BULK }
            bulkEndpoints.any { it.direction == UsbConstants.USB_DIR_IN } &&
                bulkEndpoints.any { it.direction == UsbConstants.USB_DIR_OUT }
        }
        if (radio == null) {
            toast("DS Link could not find the adapter's USB data interface")
            return
        }
        if (!busy.compareAndSet(false, true)) {
            toast("The previous DS Link session is closing. Reopen the game to retry.")
            return
        }
        try {
            System.loadLibrary("dslinkradio")
            nativePrepare()
        } catch (error: LinkageError) {
            busy.set(false)
            report("Could not load the DS Link radio", error)
            return
        }
        workerRunning = true
        val model = if (selected.productId == 0x012d) "T3U" else "T4U"
        toast("$model selected. Host Mario vs. Luigi in melonDS.")
        thread(name = "melonds-usb-ds-link") {
            var enteredNative = false
            try {
                val firmware = app.assets.open("rtw8822b_fw.bin").use { it.readBytes() }
                val connection = manager.openDevice(selected) ?: error("Could not open the USB adapter")
                val result = try {
                    check(connection.claimInterface(radio, false)) { "Could not claim the USB adapter interface" }
                    enteredNative = true
                    nativeRun(connection.fileDescriptor, firmware)
                } finally {
                    connection.close()
                    if (enteredNative) nativeRelease()
                }
                report(result)
            } catch (error: Exception) {
                report(error.message ?: "DS Link USB failed", error)
            } finally {
                handler.post {
                    workerRunning = false
                    busy.set(false)
                }
            }
        }
    }

    fun close() {
        disposed = true
        if (registered) {
            app.unregisterReceiver(receiver)
            registered = false
        }
        if (workerRunning) nativeStop()
    }

    private fun report(message: String, error: Throwable? = null) {
        if (error == null) Log.i("DSLinkRadio", message) else Log.e("DSLinkRadio", message, error)
        app.getSharedPreferences("dslink-usb", Context.MODE_PRIVATE).edit()
            .putString("last_result", message)
            .putBoolean("report_pending", message.startsWith("USB DS Link:"))
            .apply()
        handler.post { toast(message.substringBefore('\n')) }
    }

    private fun toast(message: String) {
        Toast.makeText(app, message, Toast.LENGTH_LONG).show()
    }

    companion object {
        private val busy = AtomicBoolean(false)
    }
}
