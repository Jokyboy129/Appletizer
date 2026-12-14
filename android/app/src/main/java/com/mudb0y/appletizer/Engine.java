package com.mudb0y.appletizer;

import java.io.File;
import java.io.IOException;

/** One Vocalizer engine instance bound to one voice. Not thread-safe, except stop(). */
final class Engine implements SpeechEngine {
    static {
        System.loadLibrary("appletizer");
    }

    interface Sink {
        /** PCM 16-bit mono; return false to stop. */
        boolean audio(byte[] pcm, int length);

        /** A word [start, end) of the text begins at this sample. */
        void word(int start, int end, int sample);
    }

    final String voice;
    final String language;
    final String model;
    final int sampleRate;
    private volatile long handle;

    /** library is the converted engine to run the voice on, by file name. */
    Engine(String library, File voiceDir, File commonDir, boolean useRules) throws IOException {
        String[] info = new String[4];
        handle = open(library, voiceDir.getPath(), commonDir.getPath(), useRules, info);
        voice = info[0];
        language = info[1];
        model = info[2];
        sampleRate = Integer.parseInt(info[3]);
    }

    @Override
    public int sampleRate() {
        return sampleRate;
    }

    /** Blocks until spoken or stopped; returns 0 or the engine's error code. */
    @Override
    public int speak(String text, int rate, int pitch, Sink sink) {
        long h = handle;
        return h == 0 ? 1 : speak(h, text, rate, pitch, sink);
    }

    @Override
    public synchronized void stop() {
        long h = handle;
        if (h != 0) stop(h);
    }

    @Override
    public synchronized void close() {
        if (handle != 0) {
            close(handle);
            handle = 0;
        }
    }

    private static native long open(String library, String voiceDir, String commonDir,
                                    boolean useRules, String[] info)
            throws IOException;

    private static native int speak(long handle, String text, int rate, int pitch, Sink sink);

    private static native void stop(long handle);

    private static native void close(long handle);
}
