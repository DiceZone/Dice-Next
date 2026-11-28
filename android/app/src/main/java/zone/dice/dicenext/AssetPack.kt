package zone.dice.dicenext

import android.content.Context
import java.io.File
import java.util.zip.ZipFile

/** 把 APK 里的面板和内置资源拷到应用私有目录，核心从文件系统读。 */
object AssetPack {
    private const val PREF = "dicenext"
    private const val KEY_PACK = "asset_version"

    fun sync(context: Context) {
        val files = context.filesDir
        files.mkdirs()
        File(files, "tmp").mkdirs()
        File(files, "bin").mkdirs()
        File(files, "data").mkdirs()
        File(files, "config").mkdirs()
        val version = try {
            context.packageManager.getPackageInfo(context.packageName, 0).lastUpdateTime.toString()
        } catch (_: Exception) {
            "0"
        }
        val prefs = context.getSharedPreferences(PREF, Context.MODE_PRIVATE)
        val packed = listOf(
            "web" to File(files, "web"),
            "i18n" to File(files, "i18n"),
            "decks" to File(files, "decks"),
            "card-templates" to File(files, "card-templates"),
            "docs" to File(files, "docs"),
            "data/helpdoc" to File(files, "data/helpdoc"),
            "data/plugins" to File(files, "data/plugins"),
        )
        val needRefresh = prefs.getString(KEY_PACK, "") != version ||
            !File(files, "web/dist/index.html").isFile
        if (!needRefresh) return

        // AssetManager.list() 对「文件」常返回 null，嵌套的 web/dist 会被跳过，
        // Drogon 只看到空目录，打开面板就是默认 404。改走 APK zip 条目。
        for (prefix in listOf("web", "docs", "i18n")) {
            File(files, prefix).deleteRecursively()
        }
        extractFromApk(context, files, packed)
        if (File(files, "web/dist/index.html").isFile) {
            prefs.edit().putString(KEY_PACK, version).apply()
        }
    }

    private fun extractFromApk(
        context: Context,
        files: File,
        packed: List<Pair<String, File>>,
    ) {
        val apks = mutableListOf(File(context.applicationInfo.sourceDir))
        context.applicationInfo.splitSourceDirs?.forEach { apks.add(File(it)) }
        for (apk in apks) {
            if (!apk.isFile) continue
            ZipFile(apk).use { zip ->
                val entries = zip.entries()
                while (entries.hasMoreElements()) {
                    val entry = entries.nextElement()
                    if (entry.isDirectory) continue
                    val name = entry.name.replace('\\', '/')
                    if (!name.startsWith("assets/") || name.contains("..")) continue
                    val rel = name.removePrefix("assets/")
                    val dest = destination(files, packed, rel) ?: continue
                    if (!shouldWrite(rel, dest)) continue
                    writeEntry(zip, entry, dest)
                }
            }
        }
        copyAssetFile(context, "update-mirrors.json", File(files, "update-mirrors.json"))
        copyAssetFile(context, "cacert.pem", File(files, "cacert.pem"))
    }

    private fun destination(
        files: File,
        packed: List<Pair<String, File>>,
        rel: String,
    ): File? {
        if (rel == "cacert.pem" || rel == "update-mirrors.json") return File(files, rel)
        val hit = packed.firstOrNull { rel == it.first || rel.startsWith(it.first + "/") } ?: return null
        val rest = rel.removePrefix(hit.first).trimStart('/')
        return if (rest.isEmpty()) hit.second else File(hit.second, rest)
    }

    private fun shouldWrite(rel: String, dest: File): Boolean {
        if (rel == "cacert.pem" || rel == "update-mirrors.json") return true
        if (rel == "web" || rel.startsWith("web/") ||
            rel == "docs" || rel.startsWith("docs/") ||
            rel == "i18n" || rel.startsWith("i18n/")) return true
        return !dest.exists()
    }

    private fun writeEntry(zip: ZipFile, entry: java.util.zip.ZipEntry, dest: File) {
        if (dest.canonicalFile != dest.absoluteFile) return
        dest.parentFile?.mkdirs()
        val temp = File.createTempFile(".asset-", ".tmp", dest.parentFile)
        try {
            zip.getInputStream(entry).use { input ->
                temp.outputStream().use { output -> input.copyTo(output) }
            }
            if (dest.exists()) dest.delete()
            if (!temp.renameTo(dest)) {
                android.system.Os.rename(temp.absolutePath, dest.absolutePath)
            }
        } finally {
            temp.delete()
        }
    }

    private fun copyAssetFile(context: Context, assetPath: String, target: File) {
        if (target.exists()) return
        if (target.canonicalFile != target.absoluteFile) return
        target.parentFile?.mkdirs()
        val temp = File.createTempFile(".asset-", ".tmp", target.parentFile)
        try {
            context.assets.open(assetPath).use { input ->
                temp.outputStream().use { output -> input.copyTo(output) }
            }
            if (target.exists()) target.delete()
            if (!temp.renameTo(target)) {
                android.system.Os.rename(temp.absolutePath, target.absolutePath)
            }
        } catch (_: Exception) {
            // 已在 zip 解压里写过则跳过；APK 缺文件时也不让启动崩溃。
        } finally {
            temp.delete()
        }
    }
}
