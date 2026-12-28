package net.siraj.fastcontrol.ui

import android.Manifest
import android.annotation.SuppressLint
import android.content.Context
import android.content.pm.PackageManager
import android.graphics.ImageFormat
import android.graphics.Matrix
import android.graphics.RectF
import android.graphics.SurfaceTexture
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.media.ImageReader
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.util.Size
import android.view.HapticFeedbackConstants
import android.view.Surface
import android.view.TextureView
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.displayCutoutPadding
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.navigationBarsPadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.statusBarsPadding
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.BlendMode
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.CompositingStrategy
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import kotlinx.coroutines.delay
import net.siraj.fastcontrol.QrPairingParser
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.math.abs
import androidx.compose.ui.geometry.Size as DrawSize

private const val SCAN_HINT = "Point the Camera at the Pairing QR Code"
private const val WRONG_CODE = "This Is Not a FastControl Pairing Code"

/** Full-screen pairing scanner. [onScanned] receives the raw text of a valid pairing code once. */
@Composable
fun QrScannerOverlay(
    onScanned: (String) -> Unit,
    onClose: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current.applicationContext
    val view = LocalView.current
    val scanned by rememberUpdatedState(onScanned)
    var message by remember { mutableStateOf(SCAN_HINT) }
    var hasFlash by remember { mutableStateOf(false) }
    var flash by remember { mutableStateOf(false) }
    val granted = context.checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED
    val camera = remember {
        QrCamera(
            context = context,
            onCode = { text ->
                view.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
                scanned(text)
            },
            onWrongCode = { message = WRONG_CODE },
            onReady = { hasFlash = it },
            onError = { message = it },
        )
    }

    BackHandler(onBack = onClose)
    DisposableEffect(camera) { onDispose { camera.release() } }
    LaunchedEffect(flash) { camera.setTorch(flash) }
    LaunchedEffect(message) {
        if (message == WRONG_CODE) {
            delay(2_000L)
            message = SCAN_HINT
        }
    }

    FcDarkSurface {
        Box(
            modifier
                .fillMaxSize()
                .background(FcCanvas)
                .pointerInput(Unit) { awaitPointerEventScope { while (true) awaitPointerEvent() } },
        ) {
            if (granted) {
                AndroidView(factory = { TextureView(it).also(camera::attach) }, modifier = Modifier.fillMaxSize())
                ScanFrame()
            }
            Row(
                modifier = Modifier.align(Alignment.TopCenter).fillMaxWidth().statusBarsPadding().displayCutoutPadding().padding(FcSpace.S2),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(FcSpace.S2),
            ) {
                Box(Modifier.fcFloating()) { FcIconButton(FcIcons.Close, "Close Scanner", onClose) }
                FcText("Scan Pairing Code", Fc.type.title, maxLines = 1)
            }
            Column(
                modifier = Modifier.align(Alignment.BottomCenter).fillMaxWidth().navigationBarsPadding().padding(FcSpace.S6),
                horizontalAlignment = Alignment.CenterHorizontally,
                verticalArrangement = Arrangement.spacedBy(FcSpace.S3),
            ) {
                FcText(
                    text = if (granted) message else "Allow Camera Access To Scan Pairing QR Codes",
                    style = Fc.type.body.copy(textAlign = TextAlign.Center),
                    modifier = Modifier.fcFloating(FcRadius.Md).padding(horizontal = FcSpace.S4, vertical = FcSpace.S3).semantics { liveRegion = LiveRegionMode.Polite },
                )
                if (hasFlash) TextAction(if (flash) "Turn Flash Off" else "Turn Flash On") { flash = !flash }
            }
        }
    }
}

/** Dims everything outside a square that is 68% of the short side. */
@Composable
private fun ScanFrame() {
    Canvas(Modifier.fillMaxSize().graphicsLayer { compositingStrategy = CompositingStrategy.Offscreen }) {
        val side = size.minDimension * 0.68f
        val corner = CornerRadius(16.dp.toPx())
        val origin = Offset((size.width - side) / 2f, (size.height - side) / 2f)
        drawRect(Color.Black.copy(alpha = 0.58f))
        drawRoundRect(Color.Black, origin, DrawSize(side, side), corner, blendMode = BlendMode.Clear)
        drawRoundRect(Color.White, origin, DrawSize(side, side), corner, style = Stroke(2.dp.toPx()))
    }
}

/** Camera2 preview plus QR decoding. Everything it opens is closed by [release]. */
private class QrCamera(
    private val context: Context,
    private val onCode: (String) -> Unit,
    private val onWrongCode: () -> Unit,
    private val onReady: (hasFlash: Boolean) -> Unit,
    private val onError: (String) -> Unit,
) {
    private val main = Handler(Looper.getMainLooper())
    private val thread = HandlerThread("FastControlQr").apply { start() }
    private val handler = Handler(thread.looper)
    private val released = AtomicBoolean(false)
    private val done = AtomicBoolean(false)
    private var device: CameraDevice? = null
    private var session: CameraCaptureSession? = null
    private var reader: ImageReader? = null
    private var preview: Surface? = null
    private var previewSize = Size(1280, 720)
    private var opening = false
    private var torch = false
    private var flashAvailable = false

    private fun report(block: () -> Unit) {
        main.post { if (!released.get()) block() }
    }

    fun attach(texture: TextureView) {
        texture.surfaceTextureListener = object : TextureView.SurfaceTextureListener {
            override fun onSurfaceTextureAvailable(surface: SurfaceTexture, width: Int, height: Int) {
                handler.post { open(texture, surface) }
            }

            override fun onSurfaceTextureSizeChanged(surface: SurfaceTexture, width: Int, height: Int) = fit(texture)
            override fun onSurfaceTextureDestroyed(surface: SurfaceTexture): Boolean = true
            override fun onSurfaceTextureUpdated(surface: SurfaceTexture) = Unit
        }
    }

    @SuppressLint("MissingPermission")
    private fun open(texture: TextureView, surface: SurfaceTexture) {
        if (released.get() || device != null) return
        val manager = context.getSystemService(CameraManager::class.java) ?: return report { onError("Camera Is Unavailable") }
        try {
            val cameras = manager.cameraIdList.map { it to manager.getCameraCharacteristics(it) }
            val (id, info) = cameras.firstOrNull { it.second.get(CameraCharacteristics.LENS_FACING) == CameraCharacteristics.LENS_FACING_BACK }
                ?: cameras.firstOrNull() ?: return report { onError("Camera Is Unavailable") }
            val sizes = info.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
            previewSize = nearest(sizes?.getOutputSizes(SurfaceTexture::class.java))
            val analysis = nearest(sizes?.getOutputSizes(ImageFormat.YUV_420_888))
            flashAvailable = info.get(CameraCharacteristics.FLASH_INFO_AVAILABLE) == true
            main.post { fit(texture) }
            surface.setDefaultBufferSize(previewSize.width, previewSize.height)
            preview = Surface(surface)
            reader = ImageReader.newInstance(analysis.width, analysis.height, ImageFormat.YUV_420_888, 2).apply {
                setOnImageAvailableListener(::decode, handler)
            }
            manager.openCamera(
                id,
                object : CameraDevice.StateCallback() {
                    override fun onOpened(camera: CameraDevice) {
                        opening = false
                        device = camera
                        if (released.get()) closeAll() else startSession(camera)
                    }

                    override fun onDisconnected(camera: CameraDevice) = lost(camera)

                    override fun onError(camera: CameraDevice, error: Int) {
                        lost(camera)
                        report { this@QrCamera.onError("Could Not Open the Camera") }
                    }
                },
                handler,
            )
            opening = true
        } catch (_: Exception) {
            report { onError("Could Not Open the Camera") }
        }
    }

    private fun lost(camera: CameraDevice) {
        opening = false
        camera.close()
        device = null
        if (released.get()) closeAll()
    }

    private fun nearest(choices: Array<Size>?): Size =
        choices.orEmpty().filter { it.width in 640..1920 }.minByOrNull { abs(it.width - 1280) + abs(it.height - 720) } ?: Size(1280, 720)

    @Suppress("DEPRECATION")
    private fun startSession(camera: CameraDevice) {
        val targets = listOfNotNull(preview, reader?.surface)
        runCatching {
            camera.createCaptureSession(
                targets,
                object : CameraCaptureSession.StateCallback() {
                    override fun onConfigured(configured: CameraCaptureSession) {
                        if (released.get()) return configured.close()
                        session = configured
                        startPreview()
                        report { this@QrCamera.onReady(flashAvailable) }
                    }

                    override fun onConfigureFailed(configured: CameraCaptureSession) = report { onError("Could Not Start the Camera") }
                },
                handler,
            )
        }.onFailure { report { onError("Could Not Start the Camera") } }
    }

    private fun startPreview() {
        val camera = device ?: return
        runCatching {
            val request = camera.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW).apply {
                listOfNotNull(preview, reader?.surface).forEach(::addTarget)
                set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE)
                if (flashAvailable) set(CaptureRequest.FLASH_MODE, if (torch) CaptureRequest.FLASH_MODE_TORCH else CaptureRequest.FLASH_MODE_OFF)
            }
            session?.setRepeatingRequest(request.build(), null, handler)
        }
    }

    fun setTorch(on: Boolean) {
        if (released.get()) return
        handler.post {
            torch = on
            if (flashAvailable) startPreview()
        }
    }

    private fun decode(source: ImageReader) {
        val image = runCatching { source.acquireLatestImage() }.getOrNull() ?: return
        val text = image.use { frame ->
            if (done.get() || released.get()) return
            val plane = frame.planes[0]
            val bytes = ByteArray(plane.buffer.remaining())
            plane.buffer.get(bytes)
            QrPairingParser.decodeQrFromLuminance(bytes, frame.width, frame.height, plane.rowStride)
        } ?: return
        if (QrPairingParser.parsePairingQr(text) == null) {
            report { onWrongCode() }
        } else if (done.compareAndSet(false, true)) {
            report { onCode(text) }
        }
    }

    /** Center-crops the preview for the current rotation. */
    private fun fit(texture: TextureView) {
        val width = texture.width.toFloat()
        val height = texture.height.toFloat()
        if (width <= 0f || height <= 0f) return
        val rotation = texture.display?.rotation ?: Surface.ROTATION_0
        val matrix = Matrix()
        val centerX = width / 2f
        val centerY = height / 2f
        if (rotation == Surface.ROTATION_90 || rotation == Surface.ROTATION_270) {
            val buffer = RectF(0f, 0f, previewSize.height.toFloat(), previewSize.width.toFloat())
            buffer.offset(centerX - buffer.centerX(), centerY - buffer.centerY())
            matrix.setRectToRect(RectF(0f, 0f, width, height), buffer, Matrix.ScaleToFit.FILL)
            val scale = maxOf(height / previewSize.height, width / previewSize.width)
            matrix.postScale(scale, scale, centerX, centerY)
            matrix.postRotate(90f * (rotation - 2), centerX, centerY)
        } else {
            val bufferRatio = previewSize.height.toFloat() / previewSize.width
            val viewRatio = width / height
            if (viewRatio > bufferRatio) matrix.setScale(1f, viewRatio / bufferRatio, centerX, centerY) else matrix.setScale(bufferRatio / viewRatio, 1f, centerX, centerY)
            if (rotation == Surface.ROTATION_180) matrix.postRotate(180f, centerX, centerY)
        }
        texture.setTransform(matrix)
    }

    fun release() {
        if (released.compareAndSet(false, true)) handler.post { closeAll() }
    }

    /** Runs on [handler]. The thread outlives a pending open, or that camera would never close. */
    private fun closeAll() {
        if (opening) return
        runCatching { session?.close() }
        runCatching { device?.close() }
        runCatching { reader?.close() }
        runCatching { preview?.release() }
        session = null
        device = null
        reader = null
        preview = null
        thread.quitSafely()
    }
}
