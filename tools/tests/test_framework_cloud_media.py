"""The cloud media provider in framework.jar: its plan and its runtime-split guard.

The plan test walks a small AOSP fixture (git projects and Android.bp files) the
way tools/framework/build.py does. The guard tests compile real classes with
javac and run Builder.check_cloud_media_provider on them: a class the provider
needs at run time but the split lacks (its aconfig Flags) must fail the build.
"""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
import unittest.mock

FRAMEWORK = Path(__file__).resolve().parents[1] / 'framework'
SPEC = importlib.util.spec_from_file_location('framework_cloud_media_build', FRAMEWORK / 'build.py')
BUILD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BUILD)
sys.path.insert(0, str(FRAMEWORK))
from blueprint import Config  # noqa: E402
from plan import Planner  # noqa: E402
from tree import Modules, Tree  # noqa: E402
sys.path.pop(0)

PROVIDER = 'packages/providers/MediaProvider/apex/framework/java/android/provider'
FIXTURE = {
    'frameworks/base/Android.bp': '''
java_library {
    name: "framework-minus-apex",
    srcs: ["core/java/**/*.java", "core/java/**/*.aidl", ":framework_native_aidl"],
    aidl: { export_include_dirs: ["core/java"] },
}
''',
    'frameworks/base/core/java/android/os/IThing.aidl':
        'package android.os;\nimport android.view.Surface;\ninterface IThing { void f(in Surface s); }\n',
    'frameworks/base/core/java/android/os/Bundle.aidl': 'package android.os;\nparcelable Bundle;\n',
    # android.view.Surface's AIDL declaration is outside core/java, as in AOSP.
    'frameworks/native/Android.bp': '''
filegroup {
    name: "framework_native_aidl",
    srcs: ["aidl/gui/android/view/Surface.aidl"],
}
''',
    'frameworks/native/aidl/gui/android/view/Surface.aidl': 'package android.view;\nparcelable Surface;\n',
    'packages/providers/MediaProvider/Android.bp': '''
aconfig_declarations {
    name: "mediaprovider_flags",
    package: "com.android.providers.media.flags",
    container: "com.android.mediaprovider",
    srcs: ["mediaprovider_flags.aconfig"],
}
''',
    'packages/providers/MediaProvider/mediaprovider_flags.aconfig':
        'package: "com.android.providers.media.flags"\n',
    f'{PROVIDER}/CloudMediaProvider.java': 'package android.provider;\n',
    f'{PROVIDER}/CloudMediaProviderContract.java': 'package android.provider;\n',
    f'{PROVIDER}/CmpApiVerifier.java': 'package android.provider;\n',
    f'{PROVIDER}/IAsyncContentProvider.aidl': 'package android.provider;\n',
    # As pinned: Bundle is used without an import (only Soong's -p
    # framework.aidl resolves it, by its simple name).
    f'{PROVIDER}/ICloudMediaSurfaceController.aidl':
        'package android.provider;\nimport android.view.Surface;\n'
        'oneway interface ICloudMediaSurfaceController {\n'
        '    void onSurfaceCreated(int id, in Surface s);\n'
        '    void onConfigChange(in Bundle config);\n}\n',
    f'{PROVIDER}/ICloudMediaSurfaceStateChangedCallback.aidl': 'package android.provider;\n',
}


# aidl --preprocess output in android-16.0.0_r4's form (preprocess.cpp): an
# unstructured parcelable's header values are written without quotes.
PREPROCESSED_AS_WRITTEN = (
    'parcelable android.os.Bundle;\n'
    '@JavaOnlyStableParcelable @NdkOnlyStableParcelable @RustOnlyStableParcelable\n'
    'parcelable android.os.PersistableBundle cpp_header binder/PersistableBundle.h'
    ' ndk_header android/persistable_bundle_aidl.h rust_type binder::PersistableBundle;\n'
    'parcelable android.view.Surface cpp_header gui/view/Surface.h;\n'
    'interface android.os.IThing {\n'
    '  const String NAME = "cpp_header x";\n'
    '  void f(in android.view.Surface s);\n'
    '}\n'
    'parcelable android.os.Structured {\n'
    '  int rust_type_count;\n'
    '}\n')
# The same file as -p must read it: only the header values gain quotes.
PREPROCESSED_AS_READ = PREPROCESSED_AS_WRITTEN.replace(
    'cpp_header binder/PersistableBundle.h ndk_header android/persistable_bundle_aidl.h'
    ' rust_type binder::PersistableBundle;',
    'cpp_header "binder/PersistableBundle.h" ndk_header "android/persistable_bundle_aidl.h"'
    ' rust_type "binder::PersistableBundle";').replace(
    'cpp_header gui/view/Surface.h;', 'cpp_header "gui/view/Surface.h";')


def git_projects(root, files):
    for path, text in files.items():
        full = root / path
        full.parent.mkdir(parents=True, exist_ok=True)
        full.write_text(text)
    for project in ('frameworks/base', 'frameworks/native', 'packages/providers/MediaProvider'):
        git = ['git', '-C', str(root / project), '-c', 'user.name=t', '-c', 'user.email=t@t']
        subprocess.run(git[:3] + ['init', '-q'], check=True)
        subprocess.run(git + ['add', '-A'], check=True)
        subprocess.run(git + ['commit', '-q', '-m', 'fixture'], check=True)


class CloudMediaPlanTest(unittest.TestCase):
    def test_plan_bundles_flags_and_resolves_aidl_imports_like_the_framework(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        git_projects(root, FIXTURE)
        tree = Tree(str(root))
        planner = Planner(tree, Modules(tree, Config()))
        planner.root = 'framework-minus-apex'
        planner.library('framework-minus-apex')
        planner.cloud_media_provider()
        plan = planner.plan

        aconfig = plan.tasks['aconfig']
        self.assertTrue(aconfig.bundle)
        self.assertIn('packages/providers/MediaProvider/mediaprovider_flags.aconfig',
                      aconfig.args['files'])
        cloud = plan.tasks['aidl:gesher-cloud-media-provider']
        self.assertTrue(cloud.bundle)
        self.assertEqual(cloud.args['includes_from'], 'aidl:framework-minus-apex')
        self.assertEqual(plan.cloud_media, [
            'android/provider/CloudMediaProvider', 'android/provider/CloudMediaProviderContract',
            'android/provider/CmpApiVerifier', 'android/provider/IAsyncContentProvider',
            'android/provider/ICloudMediaSurfaceController',
            'android/provider/ICloudMediaSurfaceStateChangedCallback',
            'com/android/providers/media/flags/'])

        builder = BUILD.Builder(SimpleNamespace(aosp=str(root), out=str(root / 'out'),
                                                aidl='aidl', sdk='36'))
        builder.plan = plan
        ran = []

        def fake_aidl(cmd):
            ran.append(cmd)
            # What the pinned aidl's --preprocess writes for an unstructured
            # parcelable with headers (preprocess.cpp): the values unquoted.
            Path(cmd[2]).write_text(PREPROCESSED_AS_WRITTEN)

        self.enterContext(unittest.mock.patch.object(BUILD, 'run', fake_aidl))
        cmd = builder.aidl_cmd(cloud, plan.aidl_includes[cloud.key])
        dirs = {a[2:] for a in cmd if a.startswith('-I')}
        # The PR's fixed include list (core/java, graphics/java) misses Surface.
        self.assertIn(str(root / 'frameworks/native/aidl/gui'), dirs)
        self.assertIn(str(root / 'packages/providers/MediaProvider/apex/framework/java'), dirs)
        # The framework's import root that holds android/os/Bundle.aidl.
        bundle_root = str(root / 'frameworks/base/core/java')
        self.assertTrue(os.path.isfile(os.path.join(bundle_root, 'android/os/Bundle.aidl')))
        self.assertIn(bundle_root, dirs)
        # The framework's types, preprocessed with its own include directories
        # and source roots, as -p: the controller's unimported Bundle resolves.
        preprocessed = cmd[cmd.index('-p') + 1]
        [pre] = ran
        self.assertEqual(pre[:3], ['aidl', '--preprocess', preprocessed])
        self.assertIn(f'-I{bundle_root}', pre)
        self.assertIn(f'-I{root}/frameworks/native/aidl/gui', pre)
        self.assertIn(os.path.join(bundle_root, 'android/os/Bundle.aidl'), pre)
        self.assertNotIn('-p', pre)
        # The file -p reads holds the headers quoted, as aidl's grammar needs.
        self.assertEqual(Path(preprocessed).read_text(), PREPROCESSED_AS_READ)

    def test_preprocessed_headers_are_quoted_once(self):
        self.assertEqual(BUILD.quote_unstructured_headers(PREPROCESSED_AS_WRITTEN),
                         PREPROCESSED_AS_READ)
        # Already quoted (or no headers at all): unchanged.
        self.assertEqual(BUILD.quote_unstructured_headers(PREPROCESSED_AS_READ),
                         PREPROCESSED_AS_READ)

    def test_missing_flag_declarations_fail_the_plan(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        files = dict(FIXTURE)
        files['packages/providers/MediaProvider/Android.bp'] = ''
        git_projects(root, files)
        tree = Tree(str(root))
        planner = Planner(tree, Modules(tree, Config()))
        planner.root = 'framework-minus-apex'
        planner.library('framework-minus-apex')
        with self.assertRaisesRegex(RuntimeError, 'com.android.providers.media.flags'):
            planner.cloud_media_provider()


JAVA = {
    'android/provider/CloudMediaProvider.java': '''
package android.provider;
public abstract class CloudMediaProvider {
    public static boolean search() {
        return com.android.providers.media.flags.Flags.cloudMediaProviderSearch();
    }
    public static String images() { return MediaStore.Images.class.getName(); }
    public static final class CloudMediaSurfaceStateChangedCallback {}
}
''',
    'android/provider/MediaStore.java': '''
package android.provider;
public final class MediaStore {
    public static final class Images { public static final class Media {} }
}
''',
    'com/android/providers/media/flags/Flags.java': '''
package com.android.providers.media.flags;
public final class Flags { public static boolean cloudMediaProviderSearch() { return false; } }
''',
    'com/android/modules/utils/build/SdkLevel.java': '''
package com.android.modules.utils.build;
public final class SdkLevel { public static boolean isAtLeastV() { return true; } }
''',
    'com/android/modules/utils/BackgroundThread.java':
        'package com.android.modules.utils;\npublic final class BackgroundThread {}\n',
    'com/android/modules/utils/HandlerExecutor.java':
        'package com.android.modules.utils;\npublic final class HandlerExecutor {}\n',
}
JAVAC = shutil.which('javac')


class JavaTypesTest(unittest.TestCase):
    def test_member_types_by_enclosing_chain(self):
        types = BUILD.java_types('''
public final class MediaStore {
    String s = "class Fake {"; char c = '{'; /* class Hidden { */
    public static final class Audio { public static final class Media {} }
    public static final class Images {
        void f() { class Local {} new Object() { }; }
        public interface ImageColumns {}
    }
    enum E { A { }, B; record R<T>(int x) {} }
    @interface Note {}
}''')
        self.assertEqual(types, {
            ('MediaStore',), ('MediaStore', 'Audio'), ('MediaStore', 'Audio', 'Media'),
            ('MediaStore', 'Images'), ('MediaStore', 'Images', 'ImageColumns'),
            ('MediaStore', 'E'), ('MediaStore', 'E', 'R'), ('MediaStore', 'Note')})


# The guard tests need javac; on GitHub Actions a missing javac fails them.
@unittest.skipUnless(JAVAC or os.environ.get('GITHUB_ACTIONS'), 'needs javac')
class CloudMediaGuardTest(unittest.TestCase):
    def setUp(self):
        self.assertTrue(JAVAC, 'javac is required on GitHub Actions')
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        src, classes = self.root / 'src', self.root / 'classes'
        for path, text in JAVA.items():
            (src / path).parent.mkdir(parents=True, exist_ok=True)
            (src / path).write_text(text)
        subprocess.run(['javac', '-nowarn', '-d', str(classes)]
                       + [str(src / p) for p in JAVA], check=True, capture_output=True)
        self.split = self.root / 'split'
        shutil.copytree(classes, self.split)
        # The framework split holds neither MediaStore (gesher-app.jar's) nor
        # SdkLevel (a module library Gesher does not ship).
        os.remove(self.split / 'android/provider/MediaStore.class')
        os.remove(self.split / 'android/provider/MediaStore$Images.class')
        os.remove(self.split / 'android/provider/MediaStore$Images$Media.class')
        shutil.rmtree(self.split / 'com/android/modules')
        self.core = self.root / 'core'
        for name in ('java/lang/Object', 'java/lang/String', 'java/lang/Class'):
            (self.core / name).parent.mkdir(parents=True, exist_ok=True)
            (self.core / f'{name}.class').write_bytes(b'')
        self.builder = BUILD.Builder(SimpleNamespace(aosp=str(self.root), out=str(self.root),
                                                     core_classes=str(self.core)))
        self.builder.plan = SimpleNamespace(cloud_media=[
            'android/provider/CloudMediaProvider', 'com/android/providers/media/flags/'])
        self.builder.CLOUD_MEDIA_REQUIRED = (
            'android/provider/CloudMediaProvider',
            'android/provider/CloudMediaProvider$CloudMediaSurfaceStateChangedCallback',
            'com/android/providers/media/flags/Flags')

    def check(self):
        self.builder.check_cloud_media_provider(str(self.split))

    def test_references_resolve_in_split_core_and_gesher_app(self):
        # MediaStore$Images resolves to app/java/android/provider/MediaStore.java.
        self.check()

    def test_flags_missing_from_split_fails(self):
        os.remove(self.split / 'com/android/providers/media/flags/Flags.class')
        with self.assertRaisesRegex(RuntimeError, 'com/android/providers/media/flags/Flags missing'):
            self.check()

    def recompile_provider(self, members):
        """CloudMediaProvider, with members added, compiled into the split."""
        src = self.root / 'src/android/provider/CloudMediaProvider.java'
        src.write_text(src.read_text().replace(
            'public static String images()', f'{members}\n    public static String images()'))
        subprocess.run(['javac', '-nowarn', '-cp', str(self.root / 'classes'), '-d',
                        str(self.split), str(src)], check=True, capture_output=True)

    def test_unshipped_dependency_fails(self):
        self.recompile_provider('public static boolean v() { return '
                                'com.android.modules.utils.build.SdkLevel.isAtLeastV(); }')
        with self.assertRaisesRegex(RuntimeError, r'com/android/modules/utils/build/SdkLevel '
                                    r'\(used by android/provider/CloudMediaProvider\)'):
            self.check()

    def test_unshipped_member_descriptor_types_fail(self):
        # Types only a field's and an abstract method's own descriptors name
        # (field_info and method_info), not any constant-pool Class entry.
        self.recompile_provider(
            'public com.android.modules.utils.BackgroundThread thread;\n'
            '    public abstract void run(com.android.modules.utils.HandlerExecutor e);')
        with self.assertRaises(RuntimeError) as e:
            self.check()
        self.assertIn('com/android/modules/utils/BackgroundThread (used by '
                      'android/provider/CloudMediaProvider)', str(e.exception))
        self.assertIn('com/android/modules/utils/HandlerExecutor (used by '
                      'android/provider/CloudMediaProvider)', str(e.exception))

    def gesher_app(self, files):
        """Stand-in gesher-app.jar sources (app/java and app/compat-java)."""
        app = self.root / 'app'
        for path, text in files.items():
            (app / path).parent.mkdir(parents=True, exist_ok=True)
            (app / path).write_text(text)
        self.builder.GESHER_APP_SOURCES = [str(app / 'java'), str(app / 'compat-java')]
        self.builder.GESHER_APP_EXCLUDED = os.path.join(str(app / 'java'), 'com', 'google', '')

    def test_nested_class_needs_its_own_enclosing_chain(self):
        # Images.Media is referenced; Audio.Media alone must not satisfy it.
        self.gesher_app({'java/android/provider/MediaStore.java': '''
package android.provider;
public final class MediaStore {
    public static final class Audio { public static final class Media {} }
    public static final class Images {}
}'''})
        self.assertTrue(self.builder.boot_class('android/provider/MediaStore$Images'))
        self.assertTrue(self.builder.boot_class('android/provider/MediaStore$Audio$Media'))
        self.assertFalse(self.builder.boot_class('android/provider/MediaStore$Images$Media'))
        self.recompile_provider('public static String media() '
                                '{ return MediaStore.Images.Media.class.getName(); }')
        with self.assertRaisesRegex(RuntimeError, r'android/provider/MediaStore\$Images\$Media '
                                    r'\(used by android/provider/CloudMediaProvider\)'):
            self.check()

    def test_app_java_com_google_is_not_on_the_boot_class_path(self):
        # app/build.sh leaves app/java/com/google out of gesher-app.jar.
        self.gesher_app({
            'java/com/google/android/gms/Stub.java': 'package com.google.android.gms;\n'
                                                     'public class Stub {}\n',
            'compat-java/android/location/Placeholder.java': 'package android.location;\n'
                                                            'public class Placeholder {}\n'})
        self.assertFalse(self.builder.boot_class('com/google/android/gms/Stub'))
        self.assertTrue(self.builder.boot_class('android/location/Placeholder'))

    def test_split_must_not_shadow_gesher_media_store(self):
        shutil.copy(self.root / 'classes/android/provider/MediaStore.class',
                    self.split / 'android/provider/MediaStore.class')
        with self.assertRaisesRegex(RuntimeError, "shadow Gesher's MediaStore"):
            self.check()


if __name__ == '__main__':
    unittest.main()
