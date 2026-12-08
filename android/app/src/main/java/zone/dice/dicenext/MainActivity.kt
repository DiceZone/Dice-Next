package zone.dice.dicenext

import android.Manifest
import android.annotation.SuppressLint
import android.app.DownloadManager
import android.content.ContentValues
import android.content.Intent
import android.content.res.Configuration
import android.net.Uri
import android.content.pm.ApplicationInfo
import android.graphics.Color
import android.graphics.drawable.ColorDrawable
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.SystemClock
import android.provider.MediaStore
import android.provider.OpenableColumns
import android.util.Base64
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.webkit.CookieManager
import android.webkit.JavascriptInterface
import android.webkit.URLUtil
import android.webkit.ValueCallback
import android.webkit.WebChromeClient
import android.webkit.WebResourceError
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.PickVisualMediaRequest
import androidx.activity.result.contract.ActivityResultContracts
import androidx.activity.result.contract.ActivityResultContracts.PickVisualMedia
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.webkit.WebSettingsCompat
import androidx.webkit.WebViewCompat
import androidx.webkit.WebViewFeature
import java.io.File
import java.io.InputStream
import java.lang.ref.WeakReference
import java.net.HttpURLConnection
import java.net.Proxy
import java.net.URL
import java.util.UUID
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors
import org.json.JSONObject

class MainActivity : AppCompatActivity() {
    private lateinit var web: WebView
    private lateinit var splashWeb: WebView
    private lateinit var splashError: TextView
    private var fileCallback: ValueCallback<Array<Uri>>? = null
    private var loadedPanel = false
    private var keepAlivePrompted = false
    private var startedLoad = false
    private var introDone = false
    private var panelPageReady = false
    private var splashFading = false
    private var pollStartedAt = 0L
    private var insetScript = ""
    private val probeExecutor = Executors.newSingleThreadExecutor()
    private val introBackup = Runnable { markIntroDone() }
    private val pendingSaves = ConcurrentHashMap<String, PendingSave>()

    private val pickFiles = registerForActivityResult(ActivityResultContracts.OpenMultipleDocuments()) { uris ->
        deliverFiles(uris)
    }
    private val pickFile = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        deliverFiles(if (uri != null) listOf(uri) else emptyList())
    }
    private val pickImage = registerForActivityResult(PickVisualMedia()) { uri ->
        deliverFiles(if (uri != null) listOf(uri) else emptyList())
    }
    private val pickImages = registerForActivityResult(ActivityResultContracts.PickMultipleVisualMedia()) { uris ->
        deliverFiles(uris)
    }
    private val pickGallery = registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        val data = result.data
        val uris = ArrayList<Uri>()
        val clip = data?.clipData
        if (clip != null) {
            for (i in 0 until clip.itemCount) clip.getItemAt(i).uri?.let(uris::add)
        } else {
            data?.data?.let(uris::add)
        }
        deliverFiles(uris)
    }

    private fun deliverFiles(uris: List<Uri>) {
        val callback = fileCallback
        fileCallback = null
        if (callback == null) return
        if (uris.isEmpty()) {
            callback.onReceiveValue(null)
            return
        }
        probeExecutor.execute {
            val copied = ArrayList<Uri>(uris.size)
            for (uri in uris) copyForWebView(uri)?.let(copied::add)
            runOnUiThread {
                callback.onReceiveValue(if (copied.isEmpty()) null else copied.toTypedArray())
            }
        }
    }

    // Photo Picker / SAF 的 content:// 只在回调当下可读。直接交给 WebView 后，
    // Chromium 再读会变成 “The requested file could not be read… permission problems”。
    // 不要为此去申请 READ_MEDIA_*：厂商会弹出「应用仅可访问所选内容」，随后其它图更读不了。
    private fun copyForWebView(uri: Uri): Uri? {
        try {
            try {
                contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION)
            } catch (_: Exception) {
            }
            val name = displayName(uri)
            val dest = File(uploadsDir(), "${SystemClock.elapsedRealtime()}-$name")
            contentResolver.openInputStream(uri)?.use { input ->
                dest.outputStream().use { input.copyTo(it) }
            } ?: return null
            if (!dest.isFile || dest.length() <= 0L) {
                dest.delete()
                return null
            }
            // FileProvider content:// 在部分 WebView 里同样读不到。
            // 同进程 file:// + allowFileAccess 才能让 Chromium 填进 <input> 的 File。
            return Uri.fromFile(dest)
        } catch (_: Exception) {
            return null
        }
    }

    private fun uploadsDir(): File {
        val dir = File(cacheDir, "uploads")
        if (!dir.exists()) dir.mkdirs()
        val stale = System.currentTimeMillis() - 3_600_000L
        dir.listFiles()?.forEach { if (it.lastModified() < stale) it.delete() }
        return dir
    }

    private fun displayName(uri: Uri): String {
        val queried = try {
            contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { cursor ->
                if (cursor.moveToFirst()) cursor.getString(0) else null
            }
        } catch (_: Exception) {
            null
        }
        return safeDownloadName(queried ?: uri.lastPathSegment ?: "upload.bin")
    }

    private fun mimeTypes(params: WebChromeClient.FileChooserParams?): Array<String> {
        val types = params?.acceptTypes.orEmpty()
            .flatMap { it.split(',', ';') }
            .map { it.trim() }
            .filter { it.isNotEmpty() }
            .map { t ->
                when (t.lowercase()) {
                    ".png" -> "image/png"
                    ".jpg", ".jpeg" -> "image/jpeg"
                    ".gif" -> "image/gif"
                    ".webp" -> "image/webp"
                    ".bmp" -> "image/bmp"
                    ".ico" -> "image/x-icon"
                    ".avif" -> "image/avif"
                    ".svg" -> "image/svg+xml"
                    ".heic" -> "image/heic"
                    ".heif" -> "image/heif"
                    ".zip" -> "application/zip"
                    ".gz", ".tgz", ".tar.gz" -> "application/gzip"
                    else -> t
                }
            }
            .distinct()
        return if (types.isEmpty()) arrayOf("*/*") else types.toTypedArray()
    }

    private fun isImageOnly(types: Array<String>): Boolean =
        types.isNotEmpty() && types.none { it == "*/*" } && types.all { it.startsWith("image/") }

    private fun launchImagePicker(multiple: Boolean) {
        if (PickVisualMedia.isPhotoPickerAvailable(this)) {
            val request = PickVisualMediaRequest(PickVisualMedia.ImageOnly)
            if (multiple) pickImages.launch(request) else pickImage.launch(request)
            return
        }
        val pick = Intent(Intent.ACTION_PICK, MediaStore.Images.Media.EXTERNAL_CONTENT_URI).apply {
            type = "image/*"
            putExtra(Intent.EXTRA_ALLOW_MULTIPLE, multiple)
        }
        try {
            pickGallery.launch(pick)
        } catch (_: Exception) {
            pickGallery.launch(
                Intent(Intent.ACTION_GET_CONTENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "image/*"
                    putExtra(Intent.EXTRA_ALLOW_MULTIPLE, multiple)
                },
            )
        }
    }

    private val notifications = registerForActivityResult(ActivityResultContracts.RequestPermission()) { }

    @SuppressLint("SetJavaScriptEnabled", "AddJavascriptInterface", "ClickableViewAccessibility")
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        WindowCompat.setDecorFitsSystemWindows(window, false)
        window.statusBarColor = Color.TRANSPARENT
        window.navigationBarColor = Color.TRANSPARENT
        if (Build.VERSION.SDK_INT >= 29) {
            window.isStatusBarContrastEnforced = false
            window.isNavigationBarContrastEnforced = false
        }
        val splashDark = splashIsDark()
        val splashBg = splashBackground(splashDark)
        window.setBackgroundDrawable(ColorDrawable(splashBg))
        applySystemChrome(dark = splashDark)
        if (Build.VERSION.SDK_INT >= 33) notifications.launch(Manifest.permission.POST_NOTIFICATIONS)
        if (applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE != 0) {
            WebView.setWebContentsDebuggingEnabled(true)
        }
        val webViewMajor = webViewMajorVersion()
        if (webViewMajor in 1 until MIN_WEBVIEW_MAJOR) {
            showOutdatedWebView(webViewMajor, splashBg, splashDark)
            return
        }
        startPanel(splashBg, splashDark)
    }

    /** Chromium major version of the system WebView, or 0 when it cannot be read. */
    private fun webViewMajorVersion(): Int {
        val agent = try {
            WebSettings.getDefaultUserAgent(this)
        } catch (_: Exception) {
            ""
        }
        Regex("""Chrome/(\d+)""").find(agent)?.let { return it.groupValues[1].toInt() }
        val name = try {
            WebViewCompat.getCurrentWebViewPackage(this)?.versionName
        } catch (_: Exception) {
            null
        }
        return name.orEmpty().substringBefore('.').toIntOrNull() ?: 0
    }

    // TV boxes without Google Play keep their factory WebView, which renders a
    // broken panel. Say so instead, and still allow opening it.
    private fun showOutdatedWebView(major: Int, background: Int, dark: Boolean) {
        val density = resources.displayMetrics.density
        val pad = (32 * density).toInt()
        val title = TextView(this).apply {
            text = getString(R.string.webview_outdated_title)
            textSize = 20f
            setTextColor(if (dark) 0xFFF1F5F9.toInt() else 0xFF0F172A.toInt())
        }
        val message = TextView(this).apply {
            text = getString(R.string.webview_outdated_message, major, MIN_WEBVIEW_MAJOR)
            textSize = 15f
            setLineSpacing(0f, 1.3f)
            setTextColor(if (dark) 0xFFCBD5E1.toInt() else 0xFF334155.toInt())
            setPadding(0, (12 * density).toInt(), 0, (20 * density).toInt())
        }
        val proceed = Button(this).apply {
            text = getString(R.string.webview_outdated_continue)
            // startPanel's setContentView replaces this page.
            setOnClickListener { startPanel(background, dark) }
        }
        val page = ScrollView(this).apply {
            setBackgroundColor(background)
            fitsSystemWindows = true
            isFillViewport = true
            addView(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(pad, pad, pad, pad)
                addView(title)
                addView(message)
                addView(proceed, LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                ))
            })
        }
        setContentView(page)
        proceed.requestFocus()
    }

    private fun startPanel(splashBg: Int, splashDark: Boolean) {
        KeepAlive.ensureService(this)
        web = WebView(this).apply {
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            )
            settings.javaScriptEnabled = true
            settings.domStorageEnabled = true
            settings.databaseEnabled = true
            // file:// 副本给 <input type=file> 用：Photo Picker 的 content:// 会被 Chromium 立刻收回。
            settings.allowFileAccess = true
            settings.allowContentAccess = true
            settings.mixedContentMode = WebSettings.MIXED_CONTENT_COMPATIBILITY_MODE
            settings.mediaPlaybackRequiresUserGesture = false
            disableForcedPageDarkening(this)
            CookieManager.getInstance().setAcceptCookie(true)
            CookieManager.getInstance().setAcceptThirdPartyCookies(this, true)
            setBackgroundColor(splashBg)
            addJavascriptInterface(JsBridge(), "DiceNext")
            webViewClient = object : WebViewClient() {
                override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest): Boolean {
                    val host = request.url.host
                    return if (host == "127.0.0.1" || host == "localhost") false else {
                        openExternal(request.url.toString())
                        true
                    }
                }

                override fun onPageFinished(view: WebView?, url: String?) {
                    pushInsetsToWeb()
                    view?.evaluateJavascript(THEME_SYNC_SCRIPT, null)
                    view?.evaluateJavascript(DROP_SW_SCRIPT, null)
                    notifyWebUiMode()
                    revealPanelIfReady(view)
                }

                override fun onReceivedError(
                    view: WebView,
                    request: WebResourceRequest,
                    error: WebResourceError,
                ) {
                    if (request.isForMainFrame) retryPanelLoad()
                }

                override fun onReceivedHttpError(
                    view: WebView,
                    request: WebResourceRequest,
                    errorResponse: WebResourceResponse,
                ) {
                    if (request.isForMainFrame && errorResponse.statusCode >= 500) retryPanelLoad()
                }
            }
            webChromeClient = object : WebChromeClient() {
                override fun onShowFileChooser(
                    view: WebView?,
                    callback: ValueCallback<Array<Uri>>?,
                    params: FileChooserParams?,
                ): Boolean {
                    fileCallback?.onReceiveValue(null)
                    fileCallback = callback
                    val types = mimeTypes(params)
                    val multiple = params?.mode == FileChooserParams.MODE_OPEN_MULTIPLE
                    return try {
                        if (isImageOnly(types)) launchImagePicker(multiple) else {
                            if (multiple) pickFiles.launch(types) else pickFile.launch(types)
                        }
                        true
                    } catch (_: Exception) {
                        fileCallback?.onReceiveValue(null)
                        fileCallback = null
                        false
                    }
                }
            }
            setDownloadListener { url, userAgent, contentDisposition, mime, _ ->
                download(url, userAgent, contentDisposition, mime)
            }
        }
        val pad = (24 * resources.displayMetrics.density).toInt()
        splashWeb = WebView(this).apply {
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            )
            setBackgroundColor(splashBg)
            setLayerType(View.LAYER_TYPE_HARDWARE, null)
            isVerticalScrollBarEnabled = false
            isHorizontalScrollBarEnabled = false
            overScrollMode = View.OVER_SCROLL_NEVER
            isClickable = true
            isFocusable = false
            settings.javaScriptEnabled = true
            settings.allowFileAccess = true
            settings.allowContentAccess = false
            settings.domStorageEnabled = false
            settings.databaseEnabled = false
            disableForcedPageDarkening(this)
            addJavascriptInterface(SplashBridge(), "Splash")
            webViewClient = object : WebViewClient() {
                override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest): Boolean = true

                override fun onPageFinished(view: WebView?, url: String?) {
                    view?.removeCallbacks(introBackup)
                    view?.postDelayed(introBackup, INTRO_MS)
                }
            }
            setOnTouchListener { _, _ -> true }
            val intro = resources.openRawResource(R.raw.dn_splash).bufferedReader().use { it.readText() }
                .replace(
                    "<html lang=\"zh-CN\">",
                    if (splashDark) "<html lang=\"zh-CN\" class=\"dark\">" else "<html lang=\"zh-CN\" class=\"light\">",
                )
            loadDataWithBaseURL(null, intro, "text/html", "utf-8", null)
        }
        splashError = TextView(this).apply {
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            )
            gravity = Gravity.CENTER
            textAlignment = View.TEXT_ALIGNMENT_CENTER
            setTextColor(if (splashDark) 0xFFFCA5A5.toInt() else 0xFFB91C1C.toInt())
            textSize = 16f
            setPadding(pad, pad, pad, pad)
            setBackgroundColor(splashBg)
            visibility = View.GONE
        }
        val root = FrameLayout(this).apply {
            setBackgroundColor(splashBg)
            addView(web)
            addView(splashWeb)
            addView(splashError)
        }
        ViewCompat.setOnApplyWindowInsetsListener(root) { _, insets ->
            applyWebInsets(insets)
            insets
        }
        setContentView(root)
        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                if (web.canGoBack() && isPanelUrl(previousHistoryUrl())) {
                    web.goBack()
                    return
                }
                if (loadedPanel && !isPanelUrl(web.url)) {
                    val origin = panelOrigin()
                    if (origin.isNotEmpty()) {
                        hideSplashImmediate()
                        web.loadUrl("$origin/index.html")
                        return
                    }
                }
                moveTaskToBack(true)
            }
        })
        splashWeb.postDelayed(introBackup, INTRO_FAILSAFE_MS)
        web.post(pollPanel)
    }

    private fun isPanelUrl(url: String?): Boolean {
        if (url.isNullOrEmpty()) return false
        val lower = url.lowercase()
        return lower.startsWith("http://127.0.0.1") || lower.startsWith("http://localhost")
    }

    private fun previousHistoryUrl(): String? {
        val hist = web.copyBackForwardList()
        val idx = hist.currentIndex
        if (idx <= 0) return null
        return hist.getItemAtIndex(idx - 1)?.url
    }

    private fun panelOrigin(): String =
        File(filesDir, ".panel-url").takeIf { it.isFile }?.readText()?.trim()
            ?.trimEnd('/')
            ?.removeSuffix("/index.html")
            .orEmpty()

    private fun panelUrl(): String {
        val origin = panelOrigin()
        return if (origin.isEmpty()) "" else "$origin/"
    }

    private fun showSplashError(message: String) {
        splashError.text = message
        splashError.visibility = View.VISIBLE
        splashError.alpha = 1f
        splashWeb.visibility = View.VISIBLE
    }

    private fun showSplashWaiting(timeout: Boolean) {
        if (splashFading || loadedPanel) return
        splashError.visibility = View.GONE
        splashWeb.visibility = View.VISIBLE
        splashWeb.alpha = 1f
        val status = (if (timeout) getString(R.string.splash_timeout) else "正在启动…")
            .replace("\\", "\\\\")
            .replace("'", "\\'")
        splashWeb.evaluateJavascript(
            "(function(){var e=document.getElementById('dn-status');if(e)e.textContent='$status';})()",
            null,
        )
    }

    private fun retryPanelLoad() {
        if (isDestroyed || loadedPanel || splashFading) return
        startedLoad = false
        panelPageReady = false
        showSplashWaiting(timeout = false)
        web.removeCallbacks(pollPanel)
        web.postDelayed(pollPanel, 400)
    }

    private fun markIntroDone() {
        if (isDestroyed || introDone) return
        introDone = true
        maybeRevealPanel()
    }

    private fun revealPanelIfReady(view: WebView?) {
        if (view == null || isDestroyed || loadedPanel || splashFading) return
        view.evaluateJavascript(OFFLINE_TITLE_SCRIPT) { raw ->
            if (isDestroyed || loadedPanel || splashFading) return@evaluateJavascript
            val title = raw.orEmpty().trim().trim('"')
            if (title.contains("无法连接") || title.contains("Cannot reach")) {
                retryPanelLoad()
                return@evaluateJavascript
            }
            panelPageReady = true
            maybeRevealPanel()
        }
    }

    private fun maybeRevealPanel() {
        if (isDestroyed || loadedPanel || splashFading) return
        if (!introDone || !panelPageReady) return
        loadedPanel = true
        splashFading = true
        splashError.visibility = View.GONE
        splashWeb.animate()
            .alpha(0f)
            .setDuration(FADE_MS)
            .withEndAction {
                hideSplashImmediate()
            }
            .start()
    }

    private fun hideSplashImmediate() {
        splashWeb.animate().cancel()
        splashWeb.visibility = View.GONE
        splashWeb.alpha = 0f
        splashError.visibility = View.GONE
        splashFading = false
        maybeShowKeepAliveGuide()
    }

    private fun panelHttpReady(origin: String): Boolean {
        return try {
            val probe = origin.trimEnd('/') + "/api/system/status"
            val conn = URL(probe).openConnection(Proxy.NO_PROXY) as HttpURLConnection
            try {
                conn.connectTimeout = 600
                conn.readTimeout = 800
                conn.instanceFollowRedirects = false
                conn.useCaches = false
                conn.requestMethod = "GET"
                conn.setRequestProperty("Accept", "application/json")
                conn.setRequestProperty("Connection", "close")
                conn.responseCode in 200..499
            } finally {
                conn.disconnect()
            }
        } catch (_: Exception) {
            false
        }
    }

    private val pollPanel = object : Runnable {
        override fun run() {
            if (isDestroyed || startedLoad || loadedPanel) return
            if (!Native.available) {
                showSplashError(getString(R.string.splash_missing_lib))
                return
            }
            val running = try {
                Native.isRunning()
            } catch (_: UnsatisfiedLinkError) {
                showSplashError(getString(R.string.splash_load_failed))
                return
            }
            if (pollStartedAt == 0L) pollStartedAt = SystemClock.elapsedRealtime()
            val elapsed = SystemClock.elapsedRealtime() - pollStartedAt
            if (elapsed > 45_000L) showSplashWaiting(timeout = true)
            val origin = panelOrigin()
            val task = this
            probeExecutor.execute {
                val ready = origin.startsWith("http://") && running && panelHttpReady(origin)
                web.post {
                    if (isDestroyed || startedLoad || loadedPanel) return@post
                    if (ready) {
                        startedLoad = true
                        web.loadUrl("$origin/index.html")
                    } else {
                        web.postDelayed(task, 300)
                    }
                }
            }
        }
    }

    inner class SplashBridge {
        @JavascriptInterface
        fun onIntroDone() {
            runOnUiThread { markIntroDone() }
        }
    }

    inner class JsBridge {
        @JavascriptInterface
        fun openUrl(url: String) {
            runOnUiThread { openExternal(url) }
        }

        @JavascriptInterface
        fun openKeepAliveSettings() {
            runOnUiThread { KeepAlive.showPanel(this@MainActivity) }
        }

        @JavascriptInterface
        fun getKeepAliveState(): String = KeepAlive.stateJson(this@MainActivity)

        @JavascriptInterface
        fun openKeepAliveItem(id: String) {
            runOnUiThread { KeepAlive.openItem(this@MainActivity, id) }
        }

        @JavascriptInterface
        fun setDark(dark: Boolean) {
            runOnUiThread { applySystemChrome(dark) }
        }

        @JavascriptInterface
        fun setThemePref(pref: String) {
            val value = when (pref) {
                "light", "dark", "system" -> pref
                else -> return
            }
            getSharedPreferences("dicenext", MODE_PRIVATE).edit().putString(THEME_PREF_KEY, value).apply()
        }

        @JavascriptInterface
        fun downloadUrl(url: String, filename: String) {
            runOnUiThread {
                val cookie = CookieManager.getInstance().getCookie(url)
                probeExecutor.execute { saveHttpDownload(url, filename, cookie) }
            }
        }

        @JavascriptInterface
        fun saveFile(base64: String, filename: String, mime: String) {
            probeExecutor.execute {
                try {
                    val bytes = Base64.decode(base64, Base64.DEFAULT)
                    val name = safeDownloadName(filename)
                    bytes.inputStream().use { writeToDownloads(name, mime.ifBlank { "application/octet-stream" }, it) }
                    runOnUiThread {
                        Toast.makeText(this@MainActivity, getString(R.string.download_saved, name), Toast.LENGTH_SHORT).show()
                    }
                } catch (e: Exception) {
                    runOnUiThread {
                        Toast.makeText(this@MainActivity, e.message ?: getString(R.string.download_failed), Toast.LENGTH_LONG).show()
                    }
                }
            }
        }

        @JavascriptInterface
        fun beginSave(filename: String, mime: String): String {
            val id = UUID.randomUUID().toString()
            val tmp = File(cacheDir, "dl-$id.bin")
            if (tmp.exists()) tmp.delete()
            pendingSaves[id] = PendingSave(
                tmp,
                safeDownloadName(filename),
                mime.ifBlank { "application/octet-stream" },
            )
            return id
        }

        @JavascriptInterface
        fun appendSave(id: String, base64: String) {
            val pending = pendingSaves[id] ?: throw IllegalArgumentException("unknown save")
            synchronized(pending) {
                pending.file.appendBytes(Base64.decode(base64, Base64.DEFAULT))
            }
        }

        @JavascriptInterface
        fun finishSave(id: String) {
            val pending = pendingSaves.remove(id) ?: return
            probeExecutor.execute {
                try {
                    pending.file.inputStream().use { writeToDownloads(pending.name, pending.mime, it) }
                    pending.file.delete()
                    runOnUiThread {
                        Toast.makeText(this@MainActivity, getString(R.string.download_saved, pending.name), Toast.LENGTH_SHORT).show()
                    }
                } catch (e: Exception) {
                    pending.file.delete()
                    runOnUiThread {
                        Toast.makeText(this@MainActivity, e.message ?: getString(R.string.download_failed), Toast.LENGTH_LONG).show()
                    }
                }
            }
        }

        @JavascriptInterface
        fun cancelSave(id: String) {
            pendingSaves.remove(id)?.file?.delete()
        }
    }

    private fun disableForcedPageDarkening(view: WebView) {
        val settings = view.settings
        if (WebViewFeature.isFeatureSupported(WebViewFeature.ALGORITHMIC_DARKENING)) {
            WebSettingsCompat.setAlgorithmicDarkeningAllowed(settings, false)
        }
        @Suppress("DEPRECATION")
        if (WebViewFeature.isFeatureSupported(WebViewFeature.FORCE_DARK)) {
            WebSettingsCompat.setForceDark(settings, WebSettingsCompat.FORCE_DARK_OFF)
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        notifyWebUiMode()
    }

    private fun notifyWebUiMode() {
        if (!::web.isInitialized) return
        val night = (resources.configuration.uiMode and Configuration.UI_MODE_NIGHT_MASK) ==
            Configuration.UI_MODE_NIGHT_YES
        web.evaluateJavascript(
            "(function(){try{window.dispatchEvent(new CustomEvent('dicenext-uimode',{detail:{night:${if (night) "true" else "false"}}}));}catch(e){}})()",
            null,
        )
    }

    private fun splashIsDark(): Boolean {
        return when (getSharedPreferences("dicenext", MODE_PRIVATE).getString(THEME_PREF_KEY, "system")) {
            "light" -> false
            "dark" -> true
            else -> (resources.configuration.uiMode and Configuration.UI_MODE_NIGHT_MASK) ==
                Configuration.UI_MODE_NIGHT_YES
        }
    }

    private fun applySystemChrome(dark: Boolean) {
        val controller = WindowInsetsControllerCompat(window, window.decorView)
        controller.isAppearanceLightStatusBars = !dark
        controller.isAppearanceLightNavigationBars = !dark
    }

    private fun applyWebInsets(insets: WindowInsetsCompat) {
        val bars = insets.getInsets(
            WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout(),
        )
        val d = resources.displayMetrics.density
        fun css(px: Int) = String.format("%.1fpx", px / d)
        insetScript = """
            (function(){
              var s=document.documentElement.style;
              s.setProperty('--app-inset-top','${css(bars.top)}');
              s.setProperty('--app-inset-right','${css(bars.right)}');
              s.setProperty('--app-inset-bottom','${css(bars.bottom)}');
              s.setProperty('--app-inset-left','${css(bars.left)}');
            })();
        """.trimIndent()
        pushInsetsToWeb()
    }

    private fun pushInsetsToWeb() {
        if (insetScript.isEmpty() || !::web.isInitialized) return
        web.evaluateJavascript(insetScript, null)
    }

    private fun openExternal(url: String) {
        val uri = try {
            Uri.parse(url)
        } catch (_: Exception) {
            return
        }
        val scheme = uri.scheme?.lowercase() ?: return
        if (scheme != "http" && scheme != "https" && scheme != "mqqapi" && scheme != "mqq") return
        val targets = ArrayList<Uri>()
        // q.qq.com 绑定页必须进 QQ 内置浏览器才会走登录；官方 jumpQQ 用 url_prefix=Base64，不是 url_content。
        if (scheme == "http" || scheme == "https") {
            val host = uri.host.orEmpty().lowercase()
            if (host == "q.qq.com" || host.endsWith(".q.qq.com") || host.endsWith(".qq.com")) {
                targets += qqForwardUri(url, encodedQuery = true)
                targets += qqForwardUri(url, encodedQuery = false)
            }
        }
        targets += uri
        for (target in targets) {
            val intent = Intent(Intent.ACTION_VIEW, target).apply {
                addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            }
            try {
                startActivity(intent)
                return
            } catch (_: Exception) {
            }
        }
        try {
            startActivity(
                Intent.createChooser(
                    Intent(Intent.ACTION_VIEW, uri).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK),
                    getString(R.string.open_url_chooser),
                ),
            )
        } catch (_: Exception) {
            Toast.makeText(this, getString(R.string.open_url_failed), Toast.LENGTH_LONG).show()
        }
    }

    /// 与 q.qq.com 绑定页自带的 jumpQQ 一致：内层参数整体 encode，Android 再加 plg_auth=1。
    private fun qqForwardUri(url: String, encodedQuery: Boolean): Uri {
        val prefix = Base64.encodeToString(url.toByteArray(Charsets.UTF_8), Base64.NO_WRAP)
        val inner = "src_type=web&version=1&url_prefix=$prefix&t=${System.currentTimeMillis()}"
        return if (encodedQuery) {
            Uri.parse("mqqapi://forward/url?${Uri.encode(inner)}&plg_auth=1")
        } else {
            Uri.parse("mqqapi://forward/url?$inner&plg_auth=1")
        }
    }

    private fun download(url: String, userAgent: String, contentDisposition: String, mime: String) {
        if (url.startsWith("blob:") || url.startsWith("data:")) {
            Toast.makeText(this, getString(R.string.download_failed), Toast.LENGTH_LONG).show()
            return
        }
        val name = URLUtil.guessFileName(url, contentDisposition, mime)
        if (isPanelDownloadUrl(url)) {
            val cookie = CookieManager.getInstance().getCookie(url)
            probeExecutor.execute { saveHttpDownload(url, name, cookie) }
            return
        }
        try {
            val request = DownloadManager.Request(Uri.parse(url)).apply {
                addRequestHeader("User-Agent", userAgent)
                CookieManager.getInstance().getCookie(url)?.let { addRequestHeader("Cookie", it) }
                setMimeType(mime)
                setNotificationVisibility(DownloadManager.Request.VISIBILITY_VISIBLE_NOTIFY_COMPLETED)
                setDestinationInExternalPublicDir(Environment.DIRECTORY_DOWNLOADS, name)
                setTitle(name)
            }
            (getSystemService(DOWNLOAD_SERVICE) as DownloadManager).enqueue(request)
            Toast.makeText(this, getString(R.string.download_started, name), Toast.LENGTH_SHORT).show()
        } catch (e: Exception) {
            Toast.makeText(this, e.message ?: getString(R.string.download_failed), Toast.LENGTH_LONG).show()
        }
    }

    private fun isPanelDownloadUrl(url: String): Boolean {
        val uri = try {
            Uri.parse(url)
        } catch (_: Exception) {
            return false
        }
        if (uri.scheme?.lowercase() != "http") return false
        val host = uri.host?.lowercase() ?: return false
        if (host != "127.0.0.1" && host != "localhost") return false
        return (uri.path ?: "").startsWith("/api/")
    }

    private fun safeDownloadName(name: String): String {
        val base = name.substringAfterLast('/').substringAfterLast('\\')
            .replace(Regex("[\\x00-\\x1f\\\\/:*?\"<>|]"), "_")
            .trim()
            .ifEmpty { "download.bin" }
        return base.take(180)
    }

    private fun saveHttpDownload(url: String, filename: String, cookie: String?) {
        if (!isPanelDownloadUrl(url)) {
            runOnUiThread {
                Toast.makeText(this, getString(R.string.download_failed), Toast.LENGTH_LONG).show()
            }
            return
        }
        val name = safeDownloadName(filename)
        runOnUiThread {
            Toast.makeText(this, getString(R.string.download_started, name), Toast.LENGTH_SHORT).show()
        }
        var conn: HttpURLConnection? = null
        try {
            conn = URL(url).openConnection(Proxy.NO_PROXY) as HttpURLConnection
            conn.connectTimeout = 15_000
            conn.readTimeout = 120_000
            conn.instanceFollowRedirects = false
            conn.useCaches = false
            conn.requestMethod = "GET"
            if (!cookie.isNullOrEmpty()) conn.setRequestProperty("Cookie", cookie)
            val code = conn.responseCode
            if (code !in 200..299) throw Exception("下载失败 ($code)")
            val type = conn.contentType?.substringBefore(';')?.trim().orEmpty()
            val mime = type.ifEmpty { "application/octet-stream" }
            if (type.contains("json")) {
                val body = conn.inputStream.bufferedReader().use { it.readText() }
                val obj = try {
                    JSONObject(body)
                } catch (_: Exception) {
                    null
                }
                if (obj != null && obj.has("code") && obj.optInt("code") != 0) {
                    throw Exception(obj.optString("message").ifBlank { getString(R.string.download_failed) })
                }
                writeToDownloads(name, mime, body.byteInputStream(Charsets.UTF_8))
            } else {
                conn.inputStream.use { writeToDownloads(name, mime, it) }
            }
            runOnUiThread {
                Toast.makeText(this, getString(R.string.download_saved, name), Toast.LENGTH_SHORT).show()
            }
        } catch (e: Exception) {
            runOnUiThread {
                Toast.makeText(this, e.message ?: getString(R.string.download_failed), Toast.LENGTH_LONG).show()
            }
        } finally {
            conn?.disconnect()
        }
    }

    private fun writeToDownloads(name: String, mime: String, input: InputStream) {
        if (Build.VERSION.SDK_INT >= 29) {
            val values = ContentValues().apply {
                put(MediaStore.MediaColumns.DISPLAY_NAME, name)
                put(MediaStore.MediaColumns.MIME_TYPE, mime)
                put(MediaStore.MediaColumns.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS)
                put(MediaStore.Downloads.IS_PENDING, 1)
            }
            val uri = contentResolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values)
                ?: throw Exception(getString(R.string.download_failed))
            try {
                contentResolver.openOutputStream(uri)?.use { input.copyTo(it) }
                    ?: throw Exception(getString(R.string.download_failed))
                values.clear()
                values.put(MediaStore.Downloads.IS_PENDING, 0)
                contentResolver.update(uri, values, null, null)
            } catch (e: Exception) {
                contentResolver.delete(uri, null, null)
                throw e
            }
            return
        }
        val dir = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
        if (!dir.exists()) dir.mkdirs()
        File(dir, name).outputStream().use { input.copyTo(it) }
    }

    private fun maybeShowKeepAliveGuide() {
        if (keepAlivePrompted || isDestroyed || !loadedPanel) return
        keepAlivePrompted = true
        KeepAlive.maybePrompt(this)
    }

    override fun onResume() {
        super.onResume()
        foregroundRef = WeakReference(this)
    }

    override fun onPause() {
        CookieManager.getInstance().flush()
        super.onPause()
    }

    override fun onDestroy() {
        if (foregroundRef?.get() == this) foregroundRef = null
        if (::web.isInitialized) web.removeCallbacks(pollPanel)
        if (::splashWeb.isInitialized) {
            splashWeb.removeCallbacks(introBackup)
            splashWeb.removeJavascriptInterface("Splash")
        }
        for (pending in pendingSaves.values) pending.file.delete()
        pendingSaves.clear()
        probeExecutor.shutdownNow()
        super.onDestroy()
    }

    private data class PendingSave(val file: File, val name: String, val mime: String)

    companion object {
        @Volatile
        private var foregroundRef: WeakReference<MainActivity>? = null

        fun foreground(): MainActivity? = foregroundRef?.get()

        // CSS: bloom 1.1s; faces 0.52s + delay ≤0.08s; particles 0.9s + delay ≤0.52s (~1.42s).
        // Wait 1.8s so the intro can finish even if HTTP is already up, then fade 480ms.
        private const val INTRO_MS = 1800L
        // The WebUI's CSS (Tailwind 4 and newer features) needs Chromium 113.
        private const val MIN_WEBVIEW_MAJOR = 113
        private const val INTRO_FAILSAFE_MS = 2800L
        private const val FADE_MS = 480L
        private const val THEME_PREF_KEY = "theme_pref"
        private val SPLASH_BG_DARK = 0xFF0A0E1C.toInt()
        private val SPLASH_BG_LIGHT = 0xFFF8FAFC.toInt()

        private fun splashBackground(dark: Boolean) = if (dark) SPLASH_BG_DARK else SPLASH_BG_LIGHT
        private const val DROP_SW_SCRIPT = """
            (function(){
              if (!navigator.serviceWorker) return;
              navigator.serviceWorker.getRegistrations().then(function(rs){
                rs.forEach(function(r){ r.unregister(); });
              });
            })();
        """
        private const val OFFLINE_TITLE_SCRIPT =
            "(function(){var h=document.querySelector('h1');return h?String(h.textContent):'';})()"
        private const val THEME_SYNC_SCRIPT = """
            (function(){
              if (window.__dicenextThemeSync) return;
              window.__dicenextThemeSync = true;
              function persistPref(){
                try {
                  var raw = localStorage.getItem('dice-app-store');
                  var pref = 'system';
                  if (raw) {
                    var parsed = JSON.parse(raw);
                    var t = parsed && parsed.state && parsed.state.theme;
                    if (t === 'light' || t === 'dark' || t === 'system') pref = t;
                  }
                  DiceNext.setThemePref(pref);
                } catch (e) {}
              }
              function sync(){
                var dark = document.documentElement.classList.contains('dark');
                try { DiceNext.setDark(dark); } catch (e) {}
              }
              persistPref();
              sync();
              new MutationObserver(sync).observe(document.documentElement, {attributes:true, attributeFilter:['class']});
            })();
        """
    }
}
