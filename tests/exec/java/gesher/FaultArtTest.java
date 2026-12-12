// Faults in an ART process (roadmap #56 N19): ART's own fault handling first
// (implicit null and stack overflow checks), then the handler an app's native
// library installed (tests/exec/fault_art_jni.c), and a fault nobody takes
// ends with ART's report and the process killed by the signal.
//
// Usage: FaultArtTest <libfaultart.so> recover|crash
package gesher;

public final class FaultArtTest {
    static native int install();
    static native long faultAndFix();
    static native int faultAndJump(int rounds);
    static native int calls();
    static native int bad();
    static native long crash();

    static final class Holder {
        int value = 7;
    }

    private static int failures;

    private static void check(boolean okay, String label) {
        System.out.println((okay ? "PASS " : "FAIL ") + label);
        if (!okay) failures++;
    }

    private static int field(Holder holder) {
        return holder.value;
    }

    private static int depth;

    private static int recurse(int n) {
        depth = n;
        return recurse(n + 1) + 1;
    }

    private static void artChecks(String when) {
        Holder none = null;
        boolean npe = false;
        try {
            field(none);
        } catch (NullPointerException expected) {
            npe = true;
        }
        check(npe, when + ": a field read through null is a NullPointerException");
        boolean overflow = false;
        try {
            recurse(0);
        } catch (StackOverflowError expected) {
            overflow = true;
        }
        check(overflow, when + ": deep recursion is a StackOverflowError");
    }

    public static void main(String[] args) {
        System.load(args[0]);
        if (args.length > 1 && args[1].equals("crash")) {
            System.out.println("FaultArtTest crash: faulting with no handler");
            System.out.flush();
            crash();
            System.out.println("FaultArtTest crash: FAIL survived the fault");
            System.exit(3);
        }
        check(field(new Holder()) == 7, "an ordinary field read");
        artChecks("before the app's handler");
        check(install() == 0, "the library installs its SIGSEGV handler");
        artChecks("with the app's handler installed (ART first)");
        check(calls() == 0, "ART's own faults did not reach the app's handler");
        long value = faultAndFix();
        check(value == 0x5eed && calls() == 1,
              "a fault in the library reached its handler, which set the pc and result");
        int landed = faultAndJump(5);
        check(landed == 5 && calls() == 6, "five faults left by siglongjmp, each delivered");
        check(bad() == 0, "every delivery had SIGSEGV, SEGV_MAPERR, si_addr 24 and the faulting pc");
        artChecks("after the app's handler ran");
        check(calls() == 6, "ART's own faults still did not reach the app's handler");
        System.out.println(failures == 0 ? "FaultArtTest all passed"
                                         : "FaultArtTest " + failures + " failures");
        System.exit(failures == 0 ? 0 : 1);
    }
}
