# ANGLE (docs/angle.md): EGL and OpenGL ES over Direct3D 11.
# Dot-sourced by run-tests.ps1: Check, $Dir and $failed are its.

# libEGL.dll/libGLESv2.dll from angle.yml, next to the probe in $Dir: a D3D11
# display (WARP when the runner has no usable adapter), a pbuffer, an ES 3
# context, shaders, a colored and a textured draw, glReadPixels.
Check 'angle: EGL on D3D11, GLES 3 shaders, draw, glReadPixels' {
  & "$Dir/angle_probe.exe"
} @('all passed')

# The same on WARP, D3D11's software rasterizer, whatever the adapter.
Check 'angle: the same on WARP' {
  & "$Dir/angle_probe.exe" --warp
} @('all passed (D3D11 WARP)')

# Skia's Ganesh GL backend over ANGLE (probes/graphics/skia_gl_probe.cc, from
# graphics.yml): a pbuffer on the WARP device, GrGLMakeNativeInterface,
# shapes, text and a bitmap drawn on the GPU and compared with Skia's CPU
# raster backend.
Check 'angle: Skia Ganesh GL over ANGLE (WARP), the same pixels as the CPU raster backend' {
  & "$Dir/skia_gl_probe.exe" --warp 'C:/Windows/Fonts/arial.ttf'
} @('all passed (Ganesh GL on ANGLE, D3D11 WARP)')

# hwui's SkiaGL pipeline over ANGLE (docs/angle.md, ADR 0030;
# tests/dex-graphics/gesher/HardwareRendererGlTest.java). The same RenderNode
# tree (a child node, text, a bitmap) is rendered by HardwareRenderer into a
# Win32 window with the CPU pipeline (the default), which saves its frame, and
# with SkiaGL (GESHER_HWUI_RENDERER=skiagl) on WARP: an EGL window surface on
# the window's HWND, eglSwapBuffers; its frame, read back with glReadPixels
# and from what Windows composed (PrintWindow with PW_RENDERFULLCONTENT), must
# match. GraphicsDex comes from 30-graphics.ps1, which also copied the font.
$hwuiFont = NoDrive (Join-Path $root 'arial.ttf')
$hwuiFrame = NoDrive (Join-Path $env:RUNNER_TEMP 'hwui-cpu-frame.bin')
GraphicsDex 'HardwareRenderer: the CPU pipeline''s frame (child node, text, bitmap) for the SkiaGL comparison' `
  HardwareRendererGlTest @($hwuiFont, $hwuiFrame, 'cpu')
$env:GESHER_HWUI_RENDERER = 'skiagl'
$env:GESHER_EGL_DEVICE = 'warp'
GraphicsDex 'HardwareRenderer: SkiaGL over ANGLE (WARP) into the Win32 window, the same frame as the CPU pipeline' `
  HardwareRendererGlTest @($hwuiFont, $hwuiFrame, 'gl', 'GESHER_HWUI_RENDERER', 'trim-resize')
Remove-Item Env:GESHER_EGL_DEVICE
Remove-Item Env:GESHER_HWUI_RENDERER

# The default stays CPU even for graphical apps until hardware acceptance.
$env:GESHER_APP_WINDOW = 'window'
GraphicsDex 'HardwareRenderer: windowed default remains SkiaCpu, same frame as CPU' `
  HardwareRendererGlTest @($hwuiFont, $hwuiFrame, 'default-cpu')

# Explicit auto must not mistake WARP for a hardware GPU.
# Compare against the previously saved CPU frame.
$env:GESHER_HWUI_RENDERER = 'auto'
$env:GESHER_EGL_DEVICE = 'warp'
GraphicsDex 'HardwareRenderer: auto chooses SkiaCpu on WARP, same frame as CPU' `
  HardwareRendererGlTest @($hwuiFont, $hwuiFrame, 'auto-cpu')
Remove-Item Env:GESHER_EGL_DEVICE
Remove-Item Env:GESHER_APP_WINDOW
Remove-Item Env:GESHER_HWUI_RENDERER

# The same chosen by Android's switch, the system property debug.hwui.renderer
# (in $ANDROID_ROOT/build.prop, which dalvikvm loads at start; here a copy of
# the test root's with the line added), on ANGLE's default device.
$propRoot = Join-Path $env:RUNNER_TEMP 'gesher-root-skiagl'
New-Item -ItemType Directory -Force $propRoot | Out-Null
@(Get-Content (Join-Path $root 'system/build.prop')) + 'debug.hwui.renderer=skiagl' |
  Set-Content (Join-Path $propRoot 'build.prop')
$androidRoot = $env:ANDROID_ROOT
$env:ANDROID_ROOT = NoDrive $propRoot
GraphicsDex 'HardwareRenderer: SkiaGL chosen by debug.hwui.renderer, on ANGLE''s default device, the same frame' `
  HardwareRendererGlTest @($hwuiFont, $hwuiFrame, 'gl', 'debug.hwui.renderer')
$env:ANDROID_ROOT = $androidRoot

# Without ANGLE, skiagl falls back to the CPU pipeline with a line saying so.
# Copy the files so the protected runtime can still grant access to the
# original distribution, which requires its files to have a single link.
$distDir = $Dir
$previousRenderer = $env:GESHER_HWUI_RENDERER
$noAngle = Join-Path $env:RUNNER_TEMP "dist-no-angle-$([Guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Path $noAngle -ErrorAction Stop | Out-Null
try {
  foreach ($file in Get-ChildItem -LiteralPath $distDir -File) {
    if ($file.Name -in @('libEGL.dll', 'libGLESv2.dll')) { continue }
    Copy-Item -LiteralPath $file.FullName -Destination $noAngle -ErrorAction Stop
  }
  $Dir = $noAngle
  $env:GESHER_HWUI_RENDERER = 'skiagl'
  GraphicsDex 'HardwareRenderer: skiagl without ANGLE falls back to the CPU pipeline, the same frame' `
    HardwareRendererGlTest @($hwuiFont, $hwuiFrame, 'fallback', 'GESHER_HWUI_RENDERER')
} finally {
  $Dir = $distDir
  $env:GESHER_HWUI_RENDERER = $previousRenderer
  Get-ChildItem -LiteralPath $noAngle -File -Force | ForEach-Object {
    Remove-Item -LiteralPath $_.FullName -Force -ErrorAction Stop
  }
  [IO.Directory]::Delete($noAngle, $false)
}

# The framework's Java OpenGL ES/EGL bindings over ANGLE (docs/angle.md, "Java
# apps"; tests/dex-graphics/gesher/GlBindingsTest.java), what GLSurfaceView and
# apps' renderers call, on WARP: EGL10 (EGLImpl) with an ES 2 context on a
# pbuffer, GLES20 shaders and glReadPixels, GLUtils.texImage2D, GL10 (GLImpl) on
# an ES 1 context, an EGL10 window surface on a Win32 window's Surface (one
# frame swapped, read back from what Windows composed), and window surfaces on
# a SurfaceView-like Surface over a SurfaceTexture (EGL10) and on the
# SurfaceTexture itself (EGL10, EGL14), whose swapped frames reach it and are
# latched by updateTexImage into an external texture.
$env:GESHER_EGL_DEVICE = 'warp'
GraphicsDex 'OpenGL ES for Java apps: EGL10 and GLES20 draw a frame (pbuffer, Win32 window, SurfaceTexture), GL10, GLUtils, EGL14' `
  GlBindingsTest @()
# SurfaceTexture consumed by OpenGL ES (docs/graphics.md "SurfaceTexture in
# OpenGL ES"; tests/dex-graphics/gesher/SurfaceTextureGlTest.java), as a video
# decoder's frames reach a compositor (Firefox's): Canvas frames latched by
# updateTexImage into a GL_TEXTURE_EXTERNAL_OES texture and sampled the right
# way up with the transform matrix, the time stamp, attach/detach between
# contexts, releaseTexImage, release, and Android's exceptions for a missing or
# different current context.
GraphicsDex 'SurfaceTexture in OpenGL ES: updateTexImage latches frames into an external texture, attach/detach, releaseTexImage, the current-context errors' `
  SurfaceTextureGlTest @()
GraphicsDex 'SurfaceTexture in OpenGL ES: producer dataspace follows the latched texture pixels' `
  SurfaceTextureGlTest @((NoDrive (Resolve-Path "$Dir/reader_buffer_test.so").Path))
GraphicsDex 'ImageReader native surface: EGL pixels, Canvas notification, queue overflow and close lifetime' `
  ImageReaderEglTest @()
GraphicsDex 'HardwareBuffer Parcel: backing descriptor, independent lifetime and published pixels' `
  HardwareBufferParcelTest @()
# A PRIVATE, GPU-sampled reader, as Flutter's platform views create it: drawn into
# through lockHardwareCanvas, lockCanvas and EGL, its images' HardwareBuffers imported
# by an NDK library (AHardwareBuffer_fromHardwareBuffer, reader_buffer_test.so from
# native-libs.yml), and camera frames still delivered to it.
GraphicsDex 'ImageReader PRIVATE: drawn into, imported through AHardwareBuffer_fromHardwareBuffer, camera frames kept' `
  ImageReaderPrivateTest @((NoDrive (Resolve-Path "$Dir/reader_buffer_test.so").Path))
# Independently exercise the old staging path even if ANGLE supports the
# direct readback extension. All ImageReader pixel/lifetime checks must pass.
$env:GESHER_EGL_DIRECT_READBACK = '0'
GraphicsDex 'ImageReader surface: forced staging fallback preserves pixels and lifetime' `
  ImageReaderEglTest @()
Remove-Item Env:GESHER_EGL_DIRECT_READBACK

# A boot that declared OpenGL ES 3.0 (ro.opengles.version=196608 in this
# process's build.prop, a copy of the test root's; docs/system-features.md) on
# WARP: the default display is WARP uncapped and gives ES 3.0, so the runners,
# which have no GPU, check the ES 3 ImageReader on Android's default display
# and that the Java bindings' eglCreateContext (compat/hwui/gl/angle_gl.cc)
# refuses an ES 3.1 context with EGL_BAD_MATCH.
$gles3Root = Join-Path $env:RUNNER_TEMP 'gesher-root-gles3'
New-Item -ItemType Directory -Force $gles3Root | Out-Null
@(Get-Content (Join-Path $root 'system/build.prop')) + 'ro.opengles.version=196608' |
  Set-Content (Join-Path $gles3Root 'build.prop')
$androidRoot = $env:ANDROID_ROOT
$env:ANDROID_ROOT = NoDrive $gles3Root
GraphicsDex 'ImageReader on a boot that declared ES 3.0 (WARP uncapped): GLES3 readback on the default display, ES 3.1 refused through EGL14' `
  ImageReaderEglTest @('declared-es3')
$env:ANDROID_ROOT = $androidRoot
Remove-Item Env:GESHER_EGL_DEVICE
