/*
 * SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings.nrsa

import android.content.Context
import android.util.Log
import com.qti.extphone.Client
import com.qti.extphone.ExtPhoneCallbackListener
import com.qti.extphone.ExtTelephonyManager
import com.qti.extphone.NrConfig
import com.qti.extphone.ServiceCallback
import com.qti.extphone.Status
import com.qti.extphone.Token
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock

/**
 * Asks Qualcomm's telephony service (com.qti.phone) for the 5G mode of the modem and changes it.
 *
 * The service answers later, on another thread. These functions wait for that answer, so they must
 * not be called on the main thread, which has to deliver the connection to the service.
 */
class NrConfigClient(private val context: Context) {

    private class Answer(val token: Int?, val success: Boolean, val mode: Int)

    private val manager = ExtTelephonyManager.getInstance(context)
    private val answers = LinkedBlockingQueue<Answer>()

    private val lock = ReentrantLock()
    private val connected = lock.newCondition()
    private var client: Client? = null

    private val listener =
        object : ExtPhoneCallbackListener() {
            override fun onSetNrConfig(slotId: Int, token: Token?, status: Status?) {
                answers.add(Answer(token?.get(), status.isSuccess(), NrConfig.NR_CONFIG_INVALID))
            }

            override fun onNrConfigStatus(
                slotId: Int,
                token: Token?,
                status: Status?,
                nrConfig: NrConfig?,
            ) {
                val mode = nrConfig?.get() ?: NrConfig.NR_CONFIG_INVALID
                answers.add(Answer(token?.get(), status.isSuccess(), mode))
            }
        }

    private val serviceCallback =
        object : ServiceCallback {
            // Also runs when the service comes back after a crash; it has forgotten us by then.
            override fun onConnected() {
                val registered =
                    try {
                        manager.registerCallbackWithEvents(context.packageName, listener, EVENTS)
                    } catch (e: RuntimeException) {
                        Log.e(TAG, "Could not register", e)
                        null
                    }
                lock.withLock {
                    client = registered
                    connected.signalAll()
                }
            }

            override fun onDisconnected() {
                lock.withLock { client = null }
            }
        }

    /** One of the NrConfig modes, or null if the modem does not say. */
    fun query(slot: Int): Int? {
        val answer = request("query", slot) { manager.queryNrConfig(slot, it) } ?: return null
        return answer.mode.takeIf { answer.success && it != NrConfig.NR_CONFIG_INVALID }
    }

    /** Returns whether the modem has taken the mode. */
    fun set(slot: Int, mode: Int): Boolean {
        val answer = request("set $mode", slot) { manager.setNrConfig(slot, NrConfig(mode), it) }
        return answer?.success ?: false
    }

    @Synchronized
    private fun request(what: String, slot: Int, send: (Client) -> Token?): Answer? {
        val client = awaitClient()
        if (client == null) {
            Log.e(TAG, "$what, slot $slot: no telephony service")
            return null
        }
        answers.clear()
        val token =
            try {
                send(client)
            } catch (e: RuntimeException) {
                Log.e(TAG, "$what, slot $slot", e)
                null
            }
        if (token == null) {
            // Refused. Register again before the next try, in case it does not know us any more.
            Log.e(TAG, "$what, slot $slot: refused by the telephony service")
            lock.withLock { this.client = null }
            return null
        }
        val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(ANSWER_TIMEOUT_S)
        while (true) {
            val answer = answers.poll(deadline - System.nanoTime(), TimeUnit.NANOSECONDS)
            if (answer == null) {
                Log.e(TAG, "$what, slot $slot: no answer from the modem")
                return null
            }
            if (answer.token == token.get()) {
                if (!answer.success) Log.e(TAG, "$what, slot $slot: refused by the modem")
                return answer
            }
        }
    }

    private fun awaitClient(): Client? {
        lock.withLock { client?.let { return it } }
        val bound =
            try {
                // Calls onConnected() right away if the service is connected already.
                manager.connectService(serviceCallback)
            } catch (e: RuntimeException) {
                Log.e(TAG, "Could not connect", e)
                false
            }
        if (!bound) {
            // Otherwise the next connectService() would wait for this one instead of binding.
            manager.disconnectService(serviceCallback)
            return null
        }
        return lock.withLock {
            var left = TimeUnit.SECONDS.toNanos(CONNECT_TIMEOUT_S)
            while (client == null && left > 0) {
                left = connected.awaitNanos(left)
            }
            client
        }
    }

    private fun Status?.isSuccess() = this?.get() == Status.SUCCESS

    private companion object {
        const val TAG = "NrConfigClient"
        const val CONNECT_TIMEOUT_S = 5L
        const val ANSWER_TIMEOUT_S = 10L

        val EVENTS =
            intArrayOf(
                ExtPhoneCallbackListener.EVENT_ON_SET_NR_CONFIG,
                ExtPhoneCallbackListener.EVENT_ON_NR_CONFIG_STATUS,
            )
    }
}
