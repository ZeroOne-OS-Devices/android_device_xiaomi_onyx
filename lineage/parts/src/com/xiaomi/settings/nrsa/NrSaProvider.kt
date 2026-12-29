/*
 * SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings.nrsa

import android.Manifest
import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.net.Uri
import android.os.Bundle
import org.zeroone.support.nrsa.NrSa

/** The onyx side of the 5G standalone switch, see [NrSa]. It has no rows, only calls. */
class NrSaProvider : ContentProvider() {

    private lateinit var controller: NrSaController

    // This app is persistent, so this runs at every start of the phone and after a crash.
    override fun onCreate(): Boolean {
        controller = NrSaController(context!!).also { it.start() }
        return true
    }

    override fun call(method: String, arg: String?, extras: Bundle?): Bundle? {
        context!!.enforceCallingPermission(Manifest.permission.MODIFY_PHONE_STATE, null)
        val subId = arg?.toIntOrNull() ?: return null
        return when (method) {
            NrSa.METHOD_GET ->
                controller.isEnabled(subId)?.let { enabled ->
                    Bundle().apply { putBoolean(NrSa.KEY_ENABLED, enabled) }
                }
            NrSa.METHOD_SET -> {
                if (extras == null || !extras.containsKey(NrSa.KEY_ENABLED)) return null
                val success = controller.setEnabled(subId, extras.getBoolean(NrSa.KEY_ENABLED))
                Bundle().apply { putBoolean(NrSa.KEY_SUCCESS, success) }
            }
            else -> null
        }
    }

    override fun query(
        uri: Uri,
        projection: Array<String>?,
        selection: String?,
        selectionArgs: Array<String>?,
        sortOrder: String?,
    ): Cursor? = null

    override fun getType(uri: Uri): String? = null

    override fun insert(uri: Uri, values: ContentValues?): Uri? = null

    override fun delete(uri: Uri, selection: String?, selectionArgs: Array<String>?): Int = 0

    override fun update(
        uri: Uri,
        values: ContentValues?,
        selection: String?,
        selectionArgs: Array<String>?,
    ): Int = 0
}
