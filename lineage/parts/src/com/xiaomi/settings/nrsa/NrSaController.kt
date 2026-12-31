/*
 * SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings.nrsa

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.UserHandle
import android.telecom.TelecomManager
import android.telephony.CarrierConfigManager
import android.telephony.SubscriptionManager
import android.telephony.TelephonyManager
import android.util.Log
import com.qti.extphone.NrConfig
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import org.zeroone.support.nrsa.NrSa

/**
 * Keeps the 5G standalone (SA) choice of every SIM.
 *
 * On lets the modem use SA and NSA networks, off leaves only NSA. The modem holds one mode for each
 * SIM slot, the user chooses for a SIM. So the choice is stored for the SIM and sent again when a
 * SIM is loaded: after a boot, after the modem has restarted and after SIMs were swapped. A SIM
 * whose switch was never touched keeps whatever mode the modem has chosen itself.
 */
class NrSaController(private val context: Context) {

    private val modem by lazy { NrConfigClient(context) }
    private val prefs by lazy { context.getSharedPreferences("nr_sa", Context.MODE_PRIVATE) }

    private val worker = Executors.newSingleThreadScheduledExecutor()

    /** The next try for each slot. Only used on [worker]. */
    private val retries = HashMap<Int, ScheduledFuture<*>>()

    private val receiver =
        object : BroadcastReceiver() {
            override fun onReceive(context: Context, intent: Intent) {
                when (intent.action) {
                    CarrierConfigManager.ACTION_CARRIER_CONFIG_CHANGED -> {
                        val slot = intent.getIntExtra(CarrierConfigManager.EXTRA_SLOT_INDEX, -1)
                        if (slot >= 0) worker.execute { restore(slot, 0) }
                    }
                    Intent.ACTION_AIRPLANE_MODE_CHANGED ->
                        if (!intent.getBooleanExtra("state", false)) {
                            worker.execute { restoreAll() }
                        }
                }
            }
        }

    fun start() {
        val filter =
            IntentFilter().apply {
                addAction(CarrierConfigManager.ACTION_CARRIER_CONFIG_CHANGED)
                addAction(Intent.ACTION_AIRPLANE_MODE_CHANGED)
            }
        context.registerReceiver(receiver, filter, Context.RECEIVER_EXPORTED)
        // Nothing to find at boot, the SIMs come later. This is for a restart of this process.
        worker.execute { restoreAll() }
    }

    /** Whether the modem may use SA for this SIM, or null if it does not say. */
    fun isEnabled(subId: Int): Boolean? {
        val slot = slotOf(subId) ?: return null
        return modem.query(slot)?.let { it != NrConfig.NR_CONFIG_NSA }
    }

    /** Returns whether the modem has taken the change. */
    fun setEnabled(subId: Int, enabled: Boolean): Boolean {
        val slot = slotOf(subId) ?: return false
        if (isInCall()) return false
        synchronized(this) {
            if (!apply(slot, enabled, always = true)) return false
            prefs.edit().putBoolean(simKey(subId), enabled).apply()
        }
        Log.i(TAG, "SA is ${if (enabled) "on" else "off"} for slot $slot")
        context.contentResolver.notifyChange(NrSa.CONTENT_URI, null, 0, UserHandle.USER_ALL)
        return true
    }

    private fun restoreAll() {
        try {
            val slots = context.getSystemService(TelephonyManager::class.java).activeModemCount
            for (slot in 0 until slots) restore(slot, 0)
        } catch (e: RuntimeException) {
            Log.e(TAG, "Could not go through the SIM slots", e)
        }
    }

    /** Runs on [worker]. */
    private fun restore(slot: Int, attempt: Int) {
        retries.remove(slot)?.cancel(false)
        val done =
            try {
                restoreOnce(slot)
            } catch (e: RuntimeException) {
                Log.e(TAG, "Could not restore slot $slot", e)
                false
            }
        // The modem may still be starting. Give up at some point, the next SIM event tries again.
        if (!done && attempt < RETRY_DELAYS_S.size) {
            retries[slot] =
                worker.schedule(
                    Runnable { restore(slot, attempt + 1) },
                    RETRY_DELAYS_S[attempt],
                    TimeUnit.SECONDS,
                )
        }
    }

    /** Returns false if it should be tried again. */
    private fun restoreOnce(slot: Int): Boolean {
        val subId = SubscriptionManager.getSubscriptionId(slot)
        if (!SubscriptionManager.isValidSubscriptionId(subId)) return true
        synchronized(this) {
            if (prefs.contains(simKey(subId))) {
                if (isInCall()) return false
                return apply(slot, prefs.getBoolean(simKey(subId), true))
            }
            // Another SIM in this slot, still with SA off from the one before: undo that.
            if (prefs.contains(slotKey(slot))) {
                if (isInCall()) return false
                val mode = prefs.getInt(slotKey(slot), NrConfig.NR_CONFIG_COMBINED_SA_NSA)
                if (!modem.set(slot, mode)) return false
                prefs.edit().remove(slotKey(slot)).apply()
            }
        }
        return true
    }

    /**
     * Brings the modem to the wanted state. If it says that it is there already, it is only told
     * again with [always]: what it says may be older than what it does.
     */
    private fun apply(slot: Int, enabled: Boolean, always: Boolean = false): Boolean {
        val current = modem.query(slot) ?: return false
        val isEnabled = current != NrConfig.NR_CONFIG_NSA
        if (always || enabled != isEnabled) {
            val mode =
                when {
                    !enabled -> NrConfig.NR_CONFIG_NSA
                    isEnabled -> current
                    else -> NrConfig.NR_CONFIG_COMBINED_SA_NSA
                }
            if (!modem.set(slot, mode)) return false
            // Believe what the modem has now, not that it said yes.
            val now = modem.query(slot)
            if (now != null && now != mode) {
                Log.e(TAG, "Slot $slot stays in mode $now instead of $mode")
                return false
            }
            if (!enabled && isEnabled) prefs.edit().putInt(slotKey(slot), current).apply()
        }
        if (enabled) prefs.edit().remove(slotKey(slot)).apply()
        return true
    }

    /** The slot of a SIM, or null if it is in none or if telephony does not answer us. */
    private fun slotOf(subId: Int): Int? {
        val slot = SubscriptionManager.getSlotIndex(subId)
        if (SubscriptionManager.isValidSlotIndex(slot)) return slot
        Log.e(TAG, "No SIM slot for subscription $subId")
        return null
    }

    private fun isInCall() =
        context.getSystemService(TelecomManager::class.java)?.isInCall ?: false

    /** The choice for a SIM. */
    private fun simKey(subId: Int) = "sim_$subId"

    /** The mode a slot had before SA was switched off, as long as it is off. */
    private fun slotKey(slot: Int) = "slot_$slot"

    private companion object {
        const val TAG = "NrSaController"
        val RETRY_DELAYS_S = longArrayOf(5, 15, 30, 60)
    }
}
