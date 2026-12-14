package dev.droidnew

import android.content.Context
import android.net.Uri
import java.io.File
import java.security.MessageDigest

/**
 * Imports the user's ROM through the Storage Access Framework into private
 * storage, normalised to big-endian (.z64) byte order and verified by SHA-1.
 */
object RomStore {
    private const val US_SHA1 = "9bef1128717f958171a4afac3ed78ee2bb4e86ce"
    private const val MAX_SIZE = 64L * 1024 * 1024

    enum class Result { OK, WRONG_ROM, UNREADABLE }

    fun romFile(context: Context) = File(context.filesDir, "rom.z64")

    fun hasValidRom(context: Context): Boolean {
        val f = romFile(context)
        return f.isFile && f.length() in 1..MAX_SIZE && sha1(f.readBytes()) == US_SHA1
    }

    fun import(context: Context, uri: Uri): Result {
        val data = try {
            context.contentResolver.openInputStream(uri)?.use { input ->
                val bytes = input.readBytes()
                if (bytes.size > MAX_SIZE) null else bytes
            }
        } catch (e: Exception) {
            null
        } ?: return Result.UNREADABLE

        if (data.size < 0x1000) return Result.UNREADABLE
        normalise(data)
        if (sha1(data) != US_SHA1) return Result.WRONG_ROM

        val out = romFile(context)
        val tmp = File(out.parentFile, "rom.tmp")
        tmp.writeBytes(data)
        if (!tmp.renameTo(out)) {
            out.delete()
            tmp.renameTo(out)
        }
        return Result.OK
    }

    /** Converts byte-swapped (.v64) and little-endian (.n64) dumps to .z64 order in place. */
    private fun normalise(d: ByteArray) {
        val b0 = d[0].toInt() and 0xFF
        val b1 = d[1].toInt() and 0xFF
        when {
            b0 == 0x37 && b1 == 0x80 -> { // v64: swap every 16-bit word
                var i = 0
                while (i + 1 < d.size) {
                    val t = d[i]; d[i] = d[i + 1]; d[i + 1] = t
                    i += 2
                }
            }
            b0 == 0x40 && b1 == 0x12 -> { // n64: reverse every 32-bit word
                var i = 0
                while (i + 3 < d.size) {
                    var t = d[i]; d[i] = d[i + 3]; d[i + 3] = t
                    t = d[i + 1]; d[i + 1] = d[i + 2]; d[i + 2] = t
                    i += 4
                }
            }
        }
    }

    private fun sha1(d: ByteArray): String =
        MessageDigest.getInstance("SHA-1").digest(d).joinToString("") { "%02x".format(it) }
}
