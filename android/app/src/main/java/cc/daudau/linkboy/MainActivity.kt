package cc.daudau.linkboy

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.graphics.*
import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioTrack
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.*
import android.widget.*
import java.io.File
import java.net.DatagramPacket
import java.net.DatagramSocket
import kotlin.concurrent.thread
import kotlin.math.abs
import kotlin.math.hypot

class MainActivity : Activity() {

    companion object {
        init {
            System.loadLibrary("linkboy")
        }
        private const val REQ_PICK_ROM = 1001
    }

    external fun nativeLoadROM(path: String): Boolean
    external fun nativeStepFrame(keys: Int, outPixels: IntArray): Int
    external fun nativeDrainAudio(outPcm: ShortArray): Int
    external fun nativeSetSpeed(mult: Int, active: Boolean)
    external fun nativeSetRewindActive(active: Boolean)
    external fun nativeGetRewindFill(): Float
    external fun nativeConfigureRewind(mins: Int, step: Int)
    external fun nativeSetAutoSaveSec(sec: Int)
    external fun nativeFlushSave()
    external fun nativeResetReloadSave()
    external fun nativeSaveState(slot: Int): Boolean
    external fun nativeLoadState(slot: Int): Boolean
    external fun nativeUndoStateOp(): Int
    external fun nativeStartHost(port: Int): Boolean
    external fun nativeConnectHost(ip: String, port: Int): Boolean
    external fun nativeDisconnect()
    external fun nativeIsLinkedClient(): Boolean

    private val prefs by lazy { getSharedPreferences("linkboy_prefs", Context.MODE_PRIVATE) }
    private val pixels = IntArray(240 * 160)
    private val bitmap = Bitmap.createBitmap(240, 160, Bitmap.Config.ARGB_8888)
    private val paint = Paint().apply { isFilterBitmap = false }

    private lateinit var gameView: GameSurfaceView
    private lateinit var speedBadge: TextView
    private lateinit var rewindBarContainer: LinearLayout
    private lateinit var rewindProgress: ProgressBar
    private lateinit var editBanner: TextView

    private val controlViews = mutableMapOf<String, View>()
    private var keysBitmask = 0
    private var spamMask = 0
    private var spamTick = 0
    private var isPickingSpam = false
    private var isEditingLayout = false
    private var isTurboActive = false
    private var currentMult = 3
    private var running = true
    private var romLoaded = false

    private val uiHandler = Handler(Looper.getMainLooper())

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        val root = FrameLayout(this).apply { setBackgroundColor(Color.parseColor("#11111B")) }

        // Main vertical layout: Top Bar + Game Screen + Controls
        val mainCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT
            )
        }

        // Top Bar
        val topBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(24, 16, 24, 8)
            gravity = Gravity.CENTER_VERTICAL
        }

        val romBtn = pillBtn("ROMs", "#313244") { openRomPicker() }
        val linkBtn = pillBtn("Link", "#313244") { showLinkDialog() }
        val menuBtn = pillBtn("Menu", "#313244") { showQuickMenu() }
        val settingsBtn = pillBtn("Settings", "#313244") { showSettingsDialog() }

        speedBadge = TextView(this).apply {
            text = "3x"
            textSize = 12f
            setTextColor(Color.BLACK)
            setBackgroundColor(Color.parseColor("#FAB387"))
            setPadding(18, 8, 18, 8)
            visibility = View.GONE
        }

        rewindProgress = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 100
            layoutParams = LinearLayout.LayoutParams(150, 24)
        }
        val rewTag = TextView(this).apply {
            text = "<< REW "
            textSize = 11f
            setTextColor(Color.parseColor("#CBA6F7"))
        }
        rewindBarContainer = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            visibility = View.GONE
            addView(rewTag)
            addView(rewindProgress)
        }

        val spacer = View(this).apply {
            layoutParams = LinearLayout.LayoutParams(0, 1, 1f)
        }

        topBar.addView(romBtn)
        topBar.addView(spaceView(12))
        topBar.addView(linkBtn)
        topBar.addView(spaceView(12))
        topBar.addView(menuBtn)
        topBar.addView(spaceView(12))
        topBar.addView(settingsBtn)
        topBar.addView(spacer)
        topBar.addView(rewindBarContainer)
        topBar.addView(speedBadge)

        gameView = GameSurfaceView(this).apply {
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f
            )
        }

        val controlsArea = buildControlsOverlay()
        mainCol.addView(topBar)
        mainCol.addView(gameView)
        mainCol.addView(controlsArea)
        root.addView(mainCol)

        editBanner = TextView(this).apply {
            text = "EDIT MODE: Drag buttons to move • Tap here when Done"
            textSize = 13f
            setTextColor(Color.BLACK)
            setBackgroundColor(Color.parseColor("#F9E2AF"))
            setPadding(24, 14, 24, 14)
            visibility = View.GONE
            setOnClickListener {
                isEditingLayout = false
                editBanner.visibility = View.GONE
            }
        }
        root.addView(editBanner, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.CENTER_HORIZONTAL
        ).apply { topMargin = 90 })

        setContentView(root)
        applySavedLayout()

        // Auto-load last/first ROM if present
        val romsDir = File(filesDir, "roms").apply { mkdirs() }
        val firstRom = romsDir.listFiles()?.firstOrNull { it.extension.equals("gba", true) }
        if (firstRom != null && nativeLoadROM(firstRom.absolutePath)) {
            romLoaded = true
        }

        startEmulationThread()
        startAudioThread()
    }

    private fun buildControlsOverlay(): View {
        val box = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(24, 8, 24, 24)
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
            )
        }

        // Shoulder & Utility row
        val topRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val btnL = holdButton("L", 9, "#45475A", 140, 84)
        val btnRew = actionPill("REW", "#CBA6F7") { down ->
            nativeSetRewindActive(down)
            uiHandler.post { rewindBarContainer.visibility = if (down) View.VISIBLE else View.GONE }
        }
        val btnSpam = Button(this).apply {
            text = "SPAM"
            textSize = 12f
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.parseColor("#45475A"))
            setOnClickListener {
                if (!isEditingLayout) {
                    isPickingSpam = !isPickingSpam
                    text = if (isPickingSpam) "PICK" else "SPAM"
                    setBackgroundColor(if (isPickingSpam) Color.parseColor("#F9E2AF") else Color.parseColor("#74C7EC"))
                    setTextColor(if (isPickingSpam) Color.BLACK else Color.WHITE)
                }
            }
        }
        val btnTurbo = Button(this).apply {
            text = "TURBO"
            textSize = 12f
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.parseColor("#895020"))
            setOnClickListener {
                if (!isEditingLayout && !nativeIsLinkedClient()) {
                    isTurboActive = !isTurboActive
                    nativeSetSpeed(currentMult, isTurboActive)
                    updateSpeedBadge()
                }
            }
        }
        val btnR = holdButton("R", 8, "#45475A", 140, 84)

        registerControl("L", btnL)
        registerControl("REW", btnRew)
        registerControl("SPAM", btnSpam)
        registerControl("TURBO", btnTurbo)
        registerControl("R", btnR)

        topRow.addView(btnL)
        topRow.addView(spaceView(16))
        topRow.addView(btnRew)
        topRow.addView(spaceView(12))
        topRow.addView(btnSpam)
        topRow.addView(spaceView(12))
        topRow.addView(btnTurbo)
        topRow.addView(View(this).apply { layoutParams = LinearLayout.LayoutParams(0, 1, 1f) })
        topRow.addView(btnR)

        // Main D-Pad, Start/Select, A/B row
        val mainRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.BOTTOM
            setPadding(0, 24, 0, 8)
        }

        val dpad = ContinuousDpadView(this)
        val btnSel = holdButton("SELECT", 2, "#313244", 130, 64)
        val btnStart = holdButton("START", 3, "#313244", 130, 64)
        val btnB = holdButton("B", 1, "#B43C4F", 130, 130)
        val btnA = holdButton("A", 0, "#3C6EB4", 130, 130)

        registerControl("DPAD", dpad)
        registerControl("SELECT", btnSel)
        registerControl("START", btnStart)
        registerControl("B", btnB)
        registerControl("A", btnA)

        val midMenu = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            addView(btnSel)
            addView(spaceView(16))
            addView(btnStart)
        }
        val abBox = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(btnB)
            addView(spaceView(24))
            addView(btnA.apply { translationY = -36f })
        }

        mainRow.addView(dpad)
        mainRow.addView(View(this).apply { layoutParams = LinearLayout.LayoutParams(0, 1, 1f) })
        mainRow.addView(midMenu)
        mainRow.addView(View(this).apply { layoutParams = LinearLayout.LayoutParams(0, 1, 1f) })
        mainRow.addView(abBox)

        box.addView(topRow)
        box.addView(mainRow)
        return box
    }

    private fun registerControl(id: String, v: View) {
        controlViews[id] = v
        var lastX = 0f
        var lastY = 0f
        v.setOnTouchListener { view, ev ->
            if (isEditingLayout) {
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN -> { lastX = ev.rawX; lastY = ev.rawY }
                    MotionEvent.ACTION_MOVE -> {
                        val dx = ev.rawX - lastX
                        val dy = ev.rawY - lastY
                        view.translationX += dx
                        view.translationY += dy
                        lastX = ev.rawX; lastY = ev.rawY
                        prefs.edit().putFloat("pos_${id}_x", view.translationX).putFloat("pos_${id}_y", view.translationY).apply()
                    }
                }
                true
            } else {
                false
            }
        }
    }

    private fun applySavedLayout() {
        for ((id, v) in controlViews) {
            v.visibility = if (prefs.getBoolean("show_$id", true)) View.VISIBLE else View.GONE
            v.translationX = prefs.getFloat("pos_${id}_x", 0f)
            v.translationY = prefs.getFloat("pos_${id}_y", 0f)
        }
    }

    private fun holdButton(label: String, bit: Int, hex: String, w: Int, h: Int): Button {
        return Button(this).apply {
            text = label
            textSize = 13f
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.parseColor(hex))
            layoutParams = LinearLayout.LayoutParams(w, h)
            setOnTouchListener { v, ev ->
                if (isEditingLayout) return@setOnTouchListener false
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        if (isPickingSpam) {
                            spamMask = spamMask xor (1 shl bit)
                            isPickingSpam = false
                            (controlViews["SPAM"] as? Button)?.apply {
                                text = "SPAM"
                                setBackgroundColor(Color.parseColor(if (spamMask != 0) "#74C7EC" else "#45475A"))
                                setTextColor(Color.WHITE)
                            }
                            v.alpha = if ((spamMask and (1 shl bit)) != 0) 0.7f else 1.0f
                        } else {
                            keysBitmask = keysBitmask or (1 shl bit)
                            v.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                        }
                        true
                    }
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                        keysBitmask = keysBitmask and (1 shl bit).inv()
                        true
                    }
                    else -> false
                }
            }
        }
    }

    private fun actionPill(label: String, hex: String, onHold: (Boolean) -> Unit): Button {
        return Button(this).apply {
            text = label
            textSize = 12f
            setTextColor(Color.BLACK)
            setBackgroundColor(Color.parseColor(hex))
            setOnTouchListener { _, ev ->
                if (isEditingLayout) return@setOnTouchListener false
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN -> { onHold(true); true }
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> { onHold(false); true }
                    else -> false
                }
            }
        }
    }

    private fun pillBtn(label: String, hex: String, onClick: () -> Unit): Button {
        return Button(this).apply {
            text = label
            textSize = 11f
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.parseColor(hex))
            setPadding(20, 8, 20, 8)
            minWidth = 0
            minimumWidth = 0
            setOnClickListener { onClick() }
        }
    }

    private fun spaceView(dp: Int) = View(this).apply {
        layoutParams = LinearLayout.LayoutParams(dp, 1)
    }

    inner class ContinuousDpadView(ctx: Context) : View(ctx) {
        private val bgPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#24FFFFFF") }
        private val activePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#88FFFFFF") }
        private val sizePx = 280

        init {
            layoutParams = LinearLayout.LayoutParams(sizePx, sizePx)
        }

        override fun onDraw(canvas: Canvas) {
            val r = width / 2f
            canvas.drawCircle(r, r, r, bgPaint)
            val cx = r; val cy = r
            if ((keysBitmask and (1 shl 6)) != 0) canvas.drawCircle(cx, cy - r * 0.55f, 32f, activePaint)
            if ((keysBitmask and (1 shl 7)) != 0) canvas.drawCircle(cx, cy + r * 0.55f, 32f, activePaint)
            if ((keysBitmask and (1 shl 5)) != 0) canvas.drawCircle(cx - r * 0.55f, cy, 32f, activePaint)
            if ((keysBitmask and (1 shl 4)) != 0) canvas.drawCircle(cx + r * 0.55f, cy, 32f, activePaint)
        }

        override fun onTouchEvent(ev: MotionEvent): Boolean {
            if (isEditingLayout) return false
            val dpadMask = (1 shl 4) or (1 shl 5) or (1 shl 6) or (1 shl 7)
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_MOVE -> {
                    val dx = ev.x - width / 2f
                    val dy = ev.y - height / 2f
                    val dist = hypot(dx.toDouble(), dy.toDouble())
                    if (isPickingSpam) {
                        if (dist > 25.0 && ev.actionMasked == MotionEvent.ACTION_DOWN) {
                            val bit = if (abs(dx) > abs(dy)) (if (dx > 0) 4 else 5) else (if (dy > 0) 7 else 6)
                            spamMask = spamMask xor (1 shl bit)
                            isPickingSpam = false
                        }
                        return true
                    }
                    var next = keysBitmask and dpadMask.inv()
                    if (dist > 25.0) {
                        val bit = if (abs(dx) > abs(dy)) (if (dx > 0) 4 else 5) else (if (dy > 0) 7 else 6)
                        if ((keysBitmask and (1 shl bit)) == 0) performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                        next = next or (1 shl bit)
                    }
                    keysBitmask = next
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    keysBitmask = keysBitmask and dpadMask.inv()
                    invalidate()
                    return true
                }
            }
            return super.onTouchEvent(ev)
        }
    }

    inner class GameSurfaceView(ctx: Context) : SurfaceView(ctx) {
        fun drawGbaFrame() {
            val canvas = holder.lockCanvas() ?: return
            try {
                canvas.drawColor(Color.BLACK)
                val vw = width.toFloat(); val vh = height.toFloat()
                val scale = minOf(vw / 240f, vh / 160f)
                val dw = 240f * scale; val dh = 160f * scale
                val left = (vw - dw) / 2f; val top = (vh - dh) / 2f
                canvas.drawBitmap(bitmap, null, RectF(left, top, left + dw, top + dh), paint)
            } finally {
                holder.unlockCanvasAndPost(canvas)
            }
        }
    }

    private fun startEmulationThread() {
        thread(isDaemon = true) {
            while (running) {
                val startNs = System.nanoTime()
                if (romLoaded) {
                    val pulse = if (spamMask != 0 && (spamTick++ % 4) < 2) spamMask else 0
                    val delayUs = nativeStepFrame(keysBitmask or pulse, pixels)
                    bitmap.setPixels(pixels, 0, 240, 0, 0, 240, 160)
                    gameView.drawGbaFrame()
                    uiHandler.post {
                        if (rewindBarContainer.visibility == View.VISIBLE) {
                            rewindProgress.progress = (nativeGetRewindFill() * 100f).toInt()
                        }
                    }
                    val elapsedUs = (System.nanoTime() - startNs) / 1000L
                    val sleepMs = (delayUs - elapsedUs) / 1000L
                    if (sleepMs > 0) Thread.sleep(sleepMs)
                } else {
                    Thread.sleep(30)
                }
            }
        }
    }

    private fun startAudioThread() {
        thread(isDaemon = true) {
            val minBuf = AudioTrack.getMinBufferSize(32768, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT)
            val track = AudioTrack.Builder()
                .setAudioAttributes(AudioAttributes.Builder()
                    .setUsage(AudioAttributes.USAGE_GAME)
                    .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                    .build())
                .setAudioFormat(AudioFormat.Builder()
                    .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                    .setSampleRate(32768)
                    .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                    .build())
                .setBufferSizeInBytes(maxOf(minBuf, 4096))
                .build()
            track.play()
            val buf = ShortArray(1024)
            while (running) {
                val n = nativeDrainAudio(buf)
                if (n > 0) track.write(buf, 0, n) else Thread.sleep(5)
            }
            track.stop()
            track.release()
        }
    }

    private fun openRomPicker() {
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
        }
        startActivityForResult(intent, REQ_PICK_ROM)
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == REQ_PICK_ROM && resultCode == RESULT_OK) {
            val uri: Uri = data?.data ?: return
            val dst = File(File(filesDir, "roms").apply { mkdirs() }, "game.gba")
            contentResolver.openInputStream(uri)?.use { inp ->
                dst.outputStream().use { out -> inp.copyTo(out) }
            }
            if (nativeLoadROM(dst.absolutePath)) {
                romLoaded = true
                Toast.makeText(this, "ROM Loaded", Toast.LENGTH_SHORT).show()
            }
        }
    }

    private fun updateSpeedBadge() {
        if (!isTurboActive) {
            speedBadge.visibility = View.GONE
        } else {
            speedBadge.visibility = View.VISIBLE
            speedBadge.text = when (currentMult) {
                255 -> "MAX"
                25 -> "0.25x"
                50 -> "0.5x"
                75 -> "0.75x"
                else -> "${currentMult}x"
            }
        }
    }

    private fun showQuickMenu() {
        val items = arrayOf(
            "Save slot 1", "Load slot 1", "Undo Last Save/Load",
            "Reset & Reload .sav",
            "Speed: 0.25x", "Speed: 0.5x", "Speed: 0.75x", "Speed: 1x",
            "Speed: 2x", "Speed: 3x", "Speed: 4x", "Speed: 8x", "Speed: MAX"
        )
        AlertDialog.Builder(this)
            .setTitle("LinkBoy Menu")
            .setItems(items) { _, w ->
                when (w) {
                    0 -> Toast.makeText(this, if (nativeSaveState(1)) "Save slot 1" else "Failed", Toast.LENGTH_SHORT).show()
                    1 -> Toast.makeText(this, if (nativeLoadState(1)) "Load slot 1" else "Empty", Toast.LENGTH_SHORT).show()
                    2 -> Toast.makeText(this, if (nativeUndoStateOp() > 0) "Undone" else "Nothing to undo", Toast.LENGTH_SHORT).show()
                    3 -> nativeResetReloadSave()
                    4 -> { currentMult = 25; isTurboActive = true; nativeSetSpeed(25, true); updateSpeedBadge() }
                    5 -> { currentMult = 50; isTurboActive = true; nativeSetSpeed(50, true); updateSpeedBadge() }
                    6 -> { currentMult = 75; isTurboActive = true; nativeSetSpeed(75, true); updateSpeedBadge() }
                    7 -> { isTurboActive = false; nativeSetSpeed(currentMult, false); updateSpeedBadge() }
                    8 -> { currentMult = 2; isTurboActive = true; nativeSetSpeed(2, true); updateSpeedBadge() }
                    9 -> { currentMult = 3; isTurboActive = true; nativeSetSpeed(3, true); updateSpeedBadge() }
                    10 -> { currentMult = 4; isTurboActive = true; nativeSetSpeed(4, true); updateSpeedBadge() }
                    11 -> { currentMult = 8; isTurboActive = true; nativeSetSpeed(8, true); updateSpeedBadge() }
                    12 -> { currentMult = 255; isTurboActive = true; nativeSetSpeed(255, true); updateSpeedBadge() }
                }
            }
            .show()
    }

    private fun showLinkDialog() {
        val opts = arrayOf("Host Link Server (Wi-Fi)", "Scan Nearby Hosts (UDP)", "Manual IP Connect", "Disconnect")
        AlertDialog.Builder(this)
            .setTitle("Link Remote (My Boy! Mode)")
            .setItems(opts) { _, w ->
                when (w) {
                    0 -> {
                        val ok = nativeStartHost(52841)
                        Toast.makeText(this, if (ok) "Hosting on Port 52841" else "Host failed", Toast.LENGTH_SHORT).show()
                    }
                    1 -> scanUdpHosts()
                    2 -> promptManualIp()
                    3 -> { nativeDisconnect(); Toast.makeText(this, "Disconnected", Toast.LENGTH_SHORT).show() }
                }
            }
            .show()
    }

    private fun scanUdpHosts() {
        thread(isDaemon = true) {
            val found = mutableListOf<Pair<String, Int>>()
            try {
                val sock = DatagramSocket(52840).apply { soTimeout = 1500; reuseAddress = true }
                val buf = ByteArray(256)
                val end = System.currentTimeMillis() + 1500
                while (System.currentTimeMillis() < end) {
                    val pkt = DatagramPacket(buf, buf.size)
                    try {
                        sock.receive(pkt)
                        val msg = String(pkt.data, 0, pkt.length)
                        val parts = msg.split(":")
                        if (parts.size >= 5 && parts[0] == "GBALINK") {
                            val ip = pkt.address.hostAddress ?: continue
                            val port = parts[4].toIntOrNull() ?: 52841
                            if (found.none { it.first == ip && it.second == port }) found.add(ip to port)
                        }
                    } catch (_: Exception) {}
                }
                sock.close()
            } catch (_: Exception) {}
            uiHandler.post {
                if (found.isEmpty()) {
                    Toast.makeText(this, "No hosts found", Toast.LENGTH_SHORT).show()
                } else {
                    val labels = found.map { "${it.first}:${it.second}" }.toTypedArray()
                    AlertDialog.Builder(this).setTitle("Select Host").setItems(labels) { _, idx ->
                        val (ip, port) = found[idx]
                        thread(isDaemon = true) {
                            val ok = nativeConnectHost(ip, port)
                            uiHandler.post { Toast.makeText(this, if (ok) "Connected to $ip" else "Failed", Toast.LENGTH_SHORT).show() }
                        }
                    }.show()
                }
            }
        }
    }

    private fun promptManualIp() {
        val input = EditText(this).apply { hint = "192.168.1.15" }
        AlertDialog.Builder(this)
            .setTitle("Enter Host IP")
            .setView(input)
            .setPositiveButton("Connect") { _, _ ->
                val ip = input.text.toString().trim()
                thread(isDaemon = true) {
                    val ok = nativeConnectHost(ip, 52841)
                    uiHandler.post { Toast.makeText(this, if (ok) "Connected!" else "Failed", Toast.LENGTH_SHORT).show() }
                }
            }
            .setNegativeButton("Cancel", null)
            .show()
    }

    private fun showSettingsDialog() {
        val opts = arrayOf(
            "Rewind Buffer: Off / 2m / 5m / 10m / 15m",
            "Auto-Save: 5s / 10s / 30s / Exit Only",
            "Toggle Buttons (Show/Hide)",
            "Move / Remap Buttons on Screen",
            "Reset Button Positions"
        )
        AlertDialog.Builder(this)
            .setTitle("Settings")
            .setItems(opts) { _, w ->
                when (w) {
                    0 -> AlertDialog.Builder(this).setTitle("Rewind Buffer")
                        .setItems(arrayOf("Off", "2 min", "5 min", "10 min", "15 min")) { _, i ->
                            val mins = intArrayOf(0, 2, 5, 10, 15)[i]
                            nativeConfigureRewind(mins, 10)
                        }.show()
                    1 -> AlertDialog.Builder(this).setTitle("Auto-Save Frequency")
                        .setItems(arrayOf("5 seconds", "10 seconds", "30 seconds", "Exit Only")) { _, i ->
                            nativeSetAutoSaveSec(intArrayOf(5, 10, 30, 0)[i])
                        }.show()
                    2 -> {
                        val ids = arrayOf("REW", "SPAM", "TURBO", "L", "R", "START", "SELECT")
                        val checked = BooleanArray(ids.size) { prefs.getBoolean("show_${ids[it]}", true) }
                        AlertDialog.Builder(this).setTitle("Show/Hide Buttons")
                            .setMultiChoiceItems(ids, checked) { _, idx, isChecked ->
                                prefs.edit().putBoolean("show_${ids[idx]}", isChecked).apply()
                                applySavedLayout()
                            }.setPositiveButton("Done", null).show()
                    }
                    3 -> { isEditingLayout = true; editBanner.visibility = View.VISIBLE }
                    4 -> {
                        val ed = prefs.edit()
                        for (id in controlViews.keys) { ed.remove("pos_${id}_x"); ed.remove("pos_${id}_y") }
                        ed.apply()
                        applySavedLayout()
                    }
                }
            }.show()
    }

    override fun onDestroy() {
        running = false
        nativeFlushSave()
        nativeDisconnect()
        super.onDestroy()
    }
}
