/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.hardware.display.DisplayManager
import android.provider.Settings
import android.util.Log
import android.view.Display
import android.view.Display.HdrCapabilities
import com.xiaomi.settings.display.ColorService

class BootCompletedReceiver : BroadcastReceiver() {

    override fun onReceive(context: Context, intent: Intent) {
        if (DEBUG) Log.d(TAG, "Received boot completed intent: ${intent.action}")
        when (intent.action) {
            Intent.ACTION_BOOT_COMPLETED -> onBootCompleted(context)
            Intent.ACTION_LOCKED_BOOT_COMPLETED -> onLockedBootCompleted(context)
        }
    }

    private fun onBootCompleted(context: Context) {
    }

    private fun onLockedBootCompleted(context: Context) {
        // Display
        ColorService.startService(context)
        overrideHdrTypes(context)

        // Status bar
        showImsIconsByDefault(context)
    }

    // The stock display HAL doesn't report Dolby Vision; MIUI adds it with its own SurfaceFlinger
    // library. Report it here so apps pick the Dolby Vision decoder.
    private fun overrideHdrTypes(context: Context) {
        val dm = context.getSystemService(DisplayManager::class.java)
        dm.overrideHdrTypes(
            Display.DEFAULT_DISPLAY,
            intArrayOf(
                HdrCapabilities.HDR_TYPE_DOLBY_VISION,
                HdrCapabilities.HDR_TYPE_HDR10,
                HdrCapabilities.HDR_TYPE_HLG,
                HdrCapabilities.HDR_TYPE_HDR10_PLUS,
            ),
        )
    }

    // SystemUI shows the HD (VoLTE/VoNR) and Wi-Fi calling icons only when these tuner keys are
    // set, and its own default is off. Turn them on once; a value that is already there (the
    // user's choice, or what the tuner page stored) is left alone.
    private fun showImsIconsByDefault(context: Context) {
        val resolver = context.contentResolver
        for (key in IMS_ICON_KEYS) {
            if (Settings.Secure.getString(resolver, key) == null) {
                Settings.Secure.putString(resolver, key, "1")
            }
        }
    }

    companion object {
        private const val TAG = "BootReceiver"
        private val DEBUG = Log.isLoggable(TAG, Log.DEBUG)

        private val IMS_ICON_KEYS = listOf("status_bar_show_hd_calling", "status_bar_show_vowifi")
    }
}
