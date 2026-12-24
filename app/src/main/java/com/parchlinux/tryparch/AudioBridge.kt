// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.Context
import android.media.AudioAttributes
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.util.Log
import java.io.File

/**
 * PipeWire -> AAudio bridge (v0.2, spec section 6.3).
 *
 * Guest side: parch-audio-forwarder streams the monitor of the
 * virtual PipeWire sink "tryparch" as 48 kHz stereo s16le PCM to
 * $XDG_RUNTIME_DIR/audio.sock.  The native side (audio_link.cpp)
 * listens on files/run/audio.sock and feeds a low-latency AAudio
 * stream.  This class owns audio focus: losing focus (incoming
 * call) pauses/drains the AAudio stream without stalling guests.
 */
class AudioBridge(private val context: Context, private val runtimeDir: File) {

    private var focusRequest: AudioFocusRequest? = null
    private var started = false

    fun start(): Boolean {
        if (started) return true
        val audioManager =
            context.getSystemService(Context.AUDIO_SERVICE) as AudioManager
        val attributes = AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_MEDIA)
            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
            .build()
        val request = AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
            .setAudioAttributes(attributes)
            .setOnAudioFocusChangeListener { change ->
                when (change) {
                    AudioManager.AUDIOFOCUS_LOSS,
                    AudioManager.AUDIOFOCUS_LOSS_TRANSIENT,
                    AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK ->
                        nativeSetPaused(true)
                    AudioManager.AUDIOFOCUS_GAIN -> nativeSetPaused(false)
                }
            }
            .build()
        focusRequest = request
        val focus = audioManager.requestAudioFocus(request)
        if (focus != AudioManager.AUDIOFOCUS_REQUEST_GRANTED) {
            Log.w(TAG, "audio focus not granted; starting paused")
        }
        started = nativeStart(runtimeDir.absolutePath)
        if (started && focus != AudioManager.AUDIOFOCUS_REQUEST_GRANTED) {
            nativeSetPaused(true)
        }
        Log.i(TAG, "audio bridge started=$started")
        return started
    }

    fun stop() {
        if (!started) return
        started = false
        nativeStop()
        focusRequest?.let { request ->
            val audioManager =
                context.getSystemService(Context.AUDIO_SERVICE) as AudioManager
            audioManager.abandonAudioFocusRequest(request)
        }
        focusRequest = null
    }

    companion object {
        private const val TAG = "tryparch-audio"

        init {
            System.loadLibrary("tryparch_host")
        }

        @JvmStatic
        external fun nativeStart(runtimeDir: String): Boolean

        @JvmStatic
        external fun nativeStop()

        @JvmStatic
        external fun nativeSetPaused(paused: Boolean)
    }
}
