package com.flind.menu;

final class Native {
    static native void setFloat(int id, float v);
    static native void setBool(int id, boolean v);
    static native int status();
    static native String debug();
}
