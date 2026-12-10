package me.magnum.melonds.ui.romlist

import android.Manifest
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Color
import android.os.Build
import android.os.Bundle
import android.widget.Toast
import androidx.activity.SystemBarStyle
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.viewModels
import androidx.appcompat.app.AppCompatActivity
import androidx.compose.material.AlertDialog
import androidx.compose.material.Text
import androidx.compose.material.TextButton
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.res.stringResource
import androidx.core.splashscreen.SplashScreen.Companion.installSplashScreen
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import dagger.hilt.android.AndroidEntryPoint
import kotlinx.coroutines.flow.collectLatest
import me.magnum.melonds.R
import me.magnum.melonds.domain.model.ConsoleType
import me.magnum.melonds.domain.model.DownloadProgress
import me.magnum.melonds.domain.model.RomScanningStatus
import me.magnum.melonds.domain.model.appupdate.AppUpdate
import me.magnum.melonds.domain.model.rom.Rom
import me.magnum.melonds.parcelables.RomParcelable
import me.magnum.melonds.ui.common.melonTextButtonColors
import me.magnum.melonds.ui.common.rom.EmulatorLaunchValidatorDelegate
import me.magnum.melonds.ui.dsiwaremanager.DSiWareManagerActivity
import me.magnum.melonds.ui.emulator.EmulatorActivity
import me.magnum.melonds.ui.romdetails.RomDetailsActivity
import me.magnum.melonds.ui.romlist.ui.DownloadProgressDialog
import me.magnum.melonds.ui.romlist.ui.NightlyUpdateDialog
import me.magnum.melonds.ui.romlist.ui.ProdUpdateAvailableDialog
import me.magnum.melonds.ui.romlist.ui.RomListScreen
import me.magnum.melonds.ui.settings.SettingsActivity
import me.magnum.melonds.ui.theme.MelonTheme

@AndroidEntryPoint
class RomListActivity : AppCompatActivity() {

    private val viewModel: RomListViewModel by viewModels()
    private val updatesViewModel: UpdatesViewModel by viewModels()
    private val usbReports by lazy { getSharedPreferences("dslink-usb", MODE_PRIVATE) }
    private val usbReportListener = android.content.SharedPreferences.OnSharedPreferenceChangeListener { _, key ->
        if (key == "report_pending" && lifecycle.currentState.isAtLeast(androidx.lifecycle.Lifecycle.State.RESUMED)) {
            showPendingUsbReport()
        }
    }

    override fun onResume() {
        super.onResume()
        usbReports.registerOnSharedPreferenceChangeListener(usbReportListener)
        showPendingUsbReport()
    }

    override fun onPause() {
        usbReports.unregisterOnSharedPreferenceChangeListener(usbReportListener)
        super.onPause()
    }

    private fun showPendingUsbReport() {
        if (isFinishing || !usbReports.getBoolean("report_pending", false)) return
        val report = usbReports.getString("last_result", null) ?: return
        usbReports.edit().remove("report_pending").apply()
        androidx.appcompat.app.AlertDialog.Builder(this)
            .setTitle("USB Link report")
            .setMessage(report)
            .setPositiveButton(android.R.string.ok, null)
            .setNeutralButton("Copy report") { _, _ ->
                getSystemService(android.content.ClipboardManager::class.java)
                    ?.setPrimaryClip(android.content.ClipData.newPlainText("USB Link report", report))
            }
            .show()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        installSplashScreen()
        enableEdgeToEdge(statusBarStyle = SystemBarStyle.dark(Color.TRANSPARENT))
        super.onCreate(savedInstanceState)
        if (savedInstanceState == null && Build.VERSION.SDK_INT >= 37) {
            val bridgeEnabled = packageManager.getApplicationInfo(
                packageName, PackageManager.GET_META_DATA
            ).metaData?.getBoolean("me.magnum.melonds.DS_RADIO_ENABLED") == true
            val permission = Manifest.permission.ACCESS_LOCAL_NETWORK
            if (bridgeEnabled && checkSelfPermission(permission) != PackageManager.PERMISSION_GRANTED) {
                requestPermissions(arrayOf(permission), 417)
            }
        }

        val emulatorLauncherValidatorDelegate = EmulatorLaunchValidatorDelegate(this, object : EmulatorLaunchValidatorDelegate.Callback {
            override fun onRomValidated(rom: Rom) {
                val intent = EmulatorActivity.getRomEmulatorActivityIntent(this@RomListActivity, rom)
                startActivity(intent)
            }

            override fun onFirmwareValidated(consoleType: ConsoleType) {
                val intent = EmulatorActivity.getFirmwareEmulatorActivityIntent(this@RomListActivity, consoleType)
                startActivity(intent)
            }

            override fun onValidationAborted() {
                // Do nothing
            }
        })

        setContent {
            val roms by viewModel.roms.collectAsStateWithLifecycle()
            val romScanningStatus by viewModel.romScanningStatus.collectAsStateWithLifecycle(initialValue = RomScanningStatus.NOT_SCANNING)
            val hasSearchDirectories by viewModel.hasSearchDirectories.collectAsStateWithLifecycle(initialValue = true)

            var currentUpdate by remember { mutableStateOf<AppUpdate?>(null) }
            var downloadProgress by remember { mutableStateOf<DownloadProgress?>(null) }
            var showInvalidDirectoryDialog by remember { mutableStateOf(false) }

            LaunchedEffect(Unit) {
                updatesViewModel.appUpdate.collectLatest {
                    currentUpdate = it
                }
            }

            LaunchedEffect(Unit) {
                updatesViewModel.updateDownloadProgressEvent.collectLatest { progress ->
                    when (progress) {
                        is DownloadProgress.DownloadUpdate -> {
                            downloadProgress = progress
                        }
                        is DownloadProgress.DownloadComplete -> {
                            downloadProgress = null
                        }
                        is DownloadProgress.DownloadFailed -> {
                            downloadProgress = null
                            Toast.makeText(this@RomListActivity, R.string.update_download_failed, Toast.LENGTH_LONG).show()
                        }
                    }
                }
            }

            LaunchedEffect(Unit) {
                viewModel.invalidDirectoryAccessEvent.collectLatest {
                    showInvalidDirectoryDialog = true
                }
            }

            MelonTheme {
                RomListScreen(
                    roms = roms,
                    isRefreshing = romScanningStatus == RomScanningStatus.SCANNING,
                    hasSearchDirectories = hasSearchDirectories,
                    onSearchQueryChange = viewModel::setRomSearchQuery,
                    onSortChange = viewModel::setRomSorting,
                    onFirmwareBoot = { consoleType ->
                        emulatorLauncherValidatorDelegate.validateFirmware(consoleType)
                    },
                    onRomSelected = { rom ->
                        viewModel.setRomLastPlayedNow(rom)
                        emulatorLauncherValidatorDelegate.validateRom(rom)
                    },
                    onRomConfigClick = { rom ->
                        val intent = Intent(this@RomListActivity, RomDetailsActivity::class.java).apply {
                            putExtra(RomDetailsActivity.KEY_ROM, RomParcelable(rom))
                        }
                        startActivity(intent)
                    },
                    onRefresh = viewModel::refreshRoms,
                    onDirectorySelected = viewModel::addRomSearchDirectory,
                    onNavigateToSettings = {
                        val intent = Intent(this@RomListActivity, SettingsActivity::class.java)
                        startActivity(intent)
                    },
                    onNavigateToDsiWareManager = {
                        val intent = Intent(this@RomListActivity, DSiWareManagerActivity::class.java)
                        startActivity(intent)
                    },
                    retrieveRomIcon = { rom ->
                        viewModel.getRomIcon(rom)
                    },
                )

                currentUpdate?.let { update ->
                    when (update.type) {
                        AppUpdate.Type.PRODUCTION -> {
                            ProdUpdateAvailableDialog(
                                update = update,
                                onUpdate = {
                                    currentUpdate = null
                                    downloadProgress = DownloadProgress.DownloadUpdate(0, 0)
                                    updatesViewModel.downloadUpdate(update)
                                },
                                onSkip = {
                                    updatesViewModel.skipUpdate(update)
                                    currentUpdate = null
                                },
                                onDismiss = {
                                    currentUpdate = null
                                },
                            )
                        }
                        AppUpdate.Type.NIGHTLY -> {
                            NightlyUpdateDialog(
                                onUpdate = {
                                    currentUpdate = null
                                    downloadProgress = DownloadProgress.DownloadUpdate(0, 0)
                                    updatesViewModel.downloadUpdate(update)
                                },
                                onDismiss = {
                                    updatesViewModel.skipUpdate(update)
                                    currentUpdate = null
                                },
                            )
                        }
                    }
                }

                (downloadProgress as? DownloadProgress.DownloadUpdate)?.let { progress ->
                    DownloadProgressDialog(
                        downloadProgress = progress,
                        onMoveToBackground = {
                            downloadProgress = null
                        },
                    )
                }

                if (showInvalidDirectoryDialog) {
                    AlertDialog(
                        onDismissRequest = { showInvalidDirectoryDialog = false },
                        title = { Text(stringResource(R.string.error_invalid_directory)) },
                        text = { Text(stringResource(R.string.error_invalid_directory_description)) },
                        confirmButton = {
                            TextButton(
                                onClick = { showInvalidDirectoryDialog = false },
                                colors = melonTextButtonColors(),
                            ) {
                                Text(stringResource(R.string.ok).uppercase())
                            }
                        },
                    )
                }
            }
        }
    }
}