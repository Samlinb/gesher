"""Contracts of tools/check_jni_registrations.py on small source trees and on this checkout."""
import importlib.util
from pathlib import Path
import tempfile
import textwrap
import unittest

TOOL = Path(__file__).resolve().parents[1] / "check_jni_registrations.py"
spec = importlib.util.spec_from_file_location("check_jni_registrations", TOOL)
check = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check)

JAVA = textwrap.dedent("""\
    package com.gesher.server;

    import android.os.Parcel;
    import java.util.List;

    /** A class with natives; "native void fake();" in a comment is not one. */
    public final class WindowsThing {
        private static native boolean nativeOpen(String name, int[] result);
        static native long nativeOpen(long handle);
        private static native byte[] nativeRead(@Nullable final Parcel parcel, long... sizes);
        private static native List<String> nativeList(java.io.File dir, Inner inner);
        // private static native void nativeCommented();
        static final class Inner {
            static native void nativeNested(Inner[][] grid);
        }
        static void notNative(int x) {}
    }
    """)

NATIVE = textwrap.dedent("""\
    #define THING_STRING "Ljava/lang/String;"
    namespace {
    const JNINativeMethod kMethods[] = {
        {"nativeOpen", "(" THING_STRING "[I)Z", GESHER_JNI(open)},
        {"nativeOpen", "(J)J", GESHER_JNI(openHandle)},
        {"nativeRead", "(Landroid/os/Parcel;[J)[B", GESHER_JNI(read)},
        {"nativeList", "(Ljava/io/File;"
                       "Lcom/gesher/server/WindowsThing$Inner;)Ljava/util/List;",
         GESHER_JNI(list)},
    };
    const JNINativeMethod kInner[] = {
        {"nativeNested", "([[Lcom/gesher/server/WindowsThing$Inner;)V", GESHER_JNI(nested)},
    };
    }  // namespace
    int register_thing(JNIEnv* env) {
      RegisterGesherNatives(env, "com/gesher/server/WindowsThing", kMethods, NELEM(kMethods));
      jclass inner = env->FindClass("com/gesher/server/WindowsThing$Inner");
      env->RegisterNatives(inner, kInner, 1);
      return 0;
    }
    """)


class SourceTree:
    """A temporary checkout with one Java class and one native source."""

    def __init__(self, native=NATIVE, java=JAVA, extra=None):
        self.dir = tempfile.TemporaryDirectory()
        self.root = Path(self.dir.name)
        files = {"app/java/com/gesher/server/WindowsThing.java": java,
                 "compat/thing/thing_jni.cc": native, **(extra or {})}
        for name, text in files.items():
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")

    def report(self):
        return check.report(self.root)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.dir.cleanup()


class MatchingTests(unittest.TestCase):
    def test_matching_tables_pass(self):
        with SourceTree() as tree:
            lines, problems = tree.report()
        self.assertEqual(problems, [])
        self.assertIn("checked: 2 com/gesher classes, 5 registered methods", lines[0])

    def test_wrong_descriptor_names_both_sides(self):
        native = NATIVE.replace('"(J)J"', '"(I)J"')
        with SourceTree(native) as tree:
            [problem] = tree.report()[1]
        self.assertIn("compat/thing/thing_jni.cc:5: com/gesher/server/WindowsThing.nativeOpen(I)J "
                      "does not match the Java native nativeOpen", problem)
        self.assertIn("(J)J (app/java/com/gesher/server/WindowsThing.java:9)", problem)

    def test_descriptor_macro_is_expanded(self):
        native = NATIVE.replace('#define THING_STRING "Ljava/lang/String;"',
                                '#define THING_STRING "Ljava/lang/Object;"')
        with SourceTree(native) as tree:
            [problem] = tree.report()[1]
        self.assertIn("nativeOpen(Ljava/lang/Object;[I)Z does not match", problem)

    def test_unreadable_descriptor_fails_instead_of_being_skipped(self):
        native = NATIVE.replace('"(J)J"', 'OpenSignature()')
        with SourceTree(native) as tree:
            [problem] = tree.report()[1]
        self.assertIn("cannot read the descriptor of com/gesher/server/WindowsThing.nativeOpen",
                      problem)

    def test_missing_method_and_commented_native_are_reported(self):
        native = NATIVE.replace('{"nativeOpen", "(J)J", GESHER_JNI(openHandle)},',
                                '{"nativeCommented", "()V", GESHER_JNI(c)},')
        with SourceTree(native) as tree:
            [problem] = tree.report()[1]
        self.assertIn("WindowsThing declares no native method nativeCommented", problem)

    def test_non_native_method_does_not_satisfy_a_row(self):
        native = NATIVE.replace('"nativeOpen", "(J)J"', '"notNative", "(I)V"')
        with SourceTree(native) as tree:
            [problem] = tree.report()[1]
        self.assertIn("declares no native method notNative", problem)

    def test_renamed_class_is_reported_once(self):
        native = NATIVE.replace('"com/gesher/server/WindowsThing"', '"com/gesher/server/WindowsThin"')
        with SourceTree(native) as tree:
            [problem] = tree.report()[1]
        self.assertIn("registers table kMethods for com/gesher/server/WindowsThin, which "
                      "app/java does not declare", problem)

    def test_find_class_variable_links_nested_class(self):
        native = NATIVE.replace('"([[Lcom/gesher/server/WindowsThing$Inner;)V"', '"([Lcom/gesher/server/WindowsThing$Inner;)V"')
        with SourceTree(native) as tree:
            [problem] = tree.report()[1]
        self.assertIn("WindowsThing$Inner.nativeNested", problem)

    def test_string_variable_and_row_struct_link_tables(self):
        native = NATIVE.replace(
            'RegisterGesherNatives(env, "com/gesher/server/WindowsThing", kMethods, NELEM(kMethods));',
            'const char* name = "com/gesher/server/WindowsThing";\n'
            '  RegisterMethods(env, name, kMethods);')
        native += ('const Table kTables[] = {\n'
                   '    {"com/gesher/server/WindowsThing$Inner", kInner, 1},\n};\n')
        with SourceTree(native) as tree:
            lines, problems = tree.report()
        self.assertEqual(problems, [])
        self.assertIn("checked: 2 com/gesher classes", lines[0])


class ScopeTests(unittest.TestCase):
    def test_framework_class_is_out_of_scope(self):
        extra = {"compat/framework/frame.cc": textwrap.dedent("""\
            static const JNINativeMethod gMethods[] = {{"nFoo", "()V", (void*)foo}};
            int r(JNIEnv* env) {
              return jniRegisterNativeMethods(env, "android/os/Foo", gMethods, 1);
            }
            """)}
        with SourceTree(extra=extra) as tree:
            lines, problems = tree.report()
        self.assertEqual(problems, [])
        self.assertIn("out of scope (framework/libcore, not in app/java): 1 classes", lines[1])

    def test_gesher_class_name_outside_a_registration_must_exist(self):
        extra = {"compat/thing/callback.cc":
                 'jclass c = env->FindClass("com/gesher/server/Gone"); // "com/gesher/x/InComment"\n'}
        with SourceTree(extra=extra) as tree:
            [problem] = tree.report()[1]
        self.assertIn("compat/thing/callback.cc:1: names com/gesher/server/Gone", problem)


class ExportedNativeTests(unittest.TestCase):
    def test_exported_symbol_needs_a_native_with_that_arity(self):
        good = ("JNIEXPORT jlong JNICALL Java_com_gesher_server_WindowsThing_nativeOpen(\n"
                "    JNIEnv* env, jclass cls, jlong handle) {\n  return 0;\n}\n")
        with SourceTree(extra={"compat/thing/exported.c": good}) as tree:
            self.assertEqual(tree.report()[1], [])
        wrong = good.replace("jclass cls, jlong handle", "jclass cls")
        with SourceTree(extra={"compat/thing/exported.c": wrong}) as tree:
            [problem] = tree.report()[1]
        self.assertIn("exports com/gesher/server/WindowsThing.nativeOpen with 0 Java "
                      "parameters", problem)

    def test_mangled_names_are_decoded(self):
        self.assertEqual(check.unmangle("native_1open"), "native_open")
        self.assertEqual(check.unmangle("Outer_00024Inner"), "Outer$Inner")


class DescriptorTests(unittest.TestCase):
    def test_unresolved_class_matches_by_simple_name_only(self):
        self.assertTrue(check.descriptors_match("(L?/Rect;)V", "(Landroid/graphics/Rect;)V"))
        self.assertFalse(check.descriptors_match("(L?/Rect;)V", "(Landroid/graphics/RectF;)V"))
        self.assertFalse(check.descriptors_match("([L?/Rect;)V", "(Landroid/graphics/Rect;)V"))
        self.assertFalse(check.descriptors_match("(I)V", "(I)Z"))


class RegisterGesherNativesDeclarationTests(unittest.TestCase):
    DECLARATION = textwrap.dedent("""\
        namespace android {
        int RegisterGesherNatives(JNIEnv* env, const char* className, const JNINativeMethod* methods,
                                  int count);  // services_natives.cc
        }
        """)
    DEFINITION = DECLARATION.replace("count);  // services_natives.cc", "count) {\n  return 0;\n}")

    def problems_with(self, name, text):
        with SourceTree(extra={name: text}) as tree:
            return tree.report()[1]

    def test_a_source_declaring_it_itself_is_reported(self):
        [problem] = self.problems_with("compat/thing/other_jni.cc", self.DECLARATION)
        self.assertIn("compat/thing/other_jni.cc:2: declares RegisterGesherNatives itself; "
                      "include gesher_jni.h", problem)

    def test_a_second_definition_is_reported(self):
        [problem] = self.problems_with("compat/thing/other_jni.cc", self.DEFINITION)
        self.assertIn("compat/thing/other_jni.cc:2: declares RegisterGesherNatives itself", problem)

    def test_the_header_and_the_one_definition_are_allowed(self):
        extra = {"compat/framework/include/gesher_jni.h": self.DECLARATION,
                 "compat/framework/services_natives.cc": self.DEFINITION}
        with SourceTree(extra=extra) as tree:
            self.assertEqual(tree.report()[1], [])

    def test_calls_and_comments_are_not_declarations(self):
        text = ("// int RegisterGesherNatives(JNIEnv* env, const char* name);\n"
                "int r(JNIEnv* env) {\n  int n = RegisterGesherNatives(env, \"a/B\", m, 0);\n"
                "  return RegisterGesherNatives(env, \"a/B\", m, 0) + n;\n}\n")
        self.assertEqual(self.problems_with("compat/thing/other_jni.cc", text), [])


class CheckoutTests(unittest.TestCase):
    def test_this_checkout_has_no_registration_mismatch(self):
        lines, problems = check.report(check.ROOT)
        self.assertEqual(problems, [])
        self.assertRegex(lines[0], r"checked: [1-9]\d* com/gesher classes")


if __name__ == "__main__":
    unittest.main()
