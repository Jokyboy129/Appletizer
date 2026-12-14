package com.mudb0y.appletizer;

/** Common synthesis contract for Vocalizer/Eloquence and Gryphon engines. */
interface SpeechEngine extends AutoCloseable {
    int sampleRate();

    /** Blocks until spoken or stopped; returns 0 on success or an engine error code. */
    int speak(String text, int rate, int pitch, Engine.Sink sink);

    /** Safe from any thread while speak() is running. */
    void stop();

    @Override
    void close();
}
