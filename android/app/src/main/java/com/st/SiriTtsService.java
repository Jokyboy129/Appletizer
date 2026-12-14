package com.st;

/**
 * Minimal JNI bridge matching the exported symbol names in libsiritjni.so
 * (Java_com_st_SiriTtsService_*) and its pushPcm([S)Z callback.
 * Not an Android Service — Appletizer's GryphonEngine wraps this class.
 */
public final class SiriTtsService {
    static {
        System.loadLibrary("siritjni");
    }

    public interface PcmReceiver {
        boolean onPcm(short[] pcm);
    }

    private volatile PcmReceiver receiver;

    public void setReceiver(PcmReceiver receiver) {
        this.receiver = receiver;
    }

    /** Called from libsiritjni.so during nativeSynth. */
    @SuppressWarnings("unused")
    public boolean pushPcm(short[] pcm) {
        PcmReceiver r = receiver;
        return r != null && pcm != null && r.onPcm(pcm);
    }

    public native long nativeInit(String voiceDir, String libPath, String routeLang,
                                  String routeVoice, boolean promptSafe);

    public native int nativeSynth(long handle, String text, int rate, int vol, int pitch);

    public native void nativeStop(long handle);

    public native void nativeShutdown(long handle);

    public native boolean nativeVoiceDegraded(long handle);

    public native String nativeLastError();
}
