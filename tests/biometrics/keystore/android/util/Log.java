package android.util;
/** Isolated host logging boundary; production framework logging is tested separately. */
public final class Log {
    public static int w(String tag, String message) { System.err.println(tag + ": " + message); return 0; }
    public static int w(String tag, String message, Throwable failure) { return w(tag, message + ": " + failure); }
    public static int e(String tag, String message, Throwable failure) { return w(tag, message, failure); }
}
