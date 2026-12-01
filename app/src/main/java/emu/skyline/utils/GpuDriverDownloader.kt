/*
 * SPDX-License-Identifier: MPL-2.0
 */

package emu.skyline.utils

import android.content.Context
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.longOrNull
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.net.HttpURLConnection
import java.net.URL

/**
 * The kind of GPU a driver repository targets
 */
enum class DriverVendor { Turnip, Mali }

/**
 * A GitHub repository that publishes driver packages as release assets
 */
data class DriverSource(val label : String, val owner : String, val repo : String, val vendor : DriverVendor) {
    val slug get() = "$owner/$repo"
}

/**
 * A downloadable driver package (a zip with a `meta.json`, the format [GpuDriverHelper.installDriver] expects)
 */
data class DriverAsset(val name : String, val url : String, val size : Long)

data class DriverRelease(val tag : String, val title : String, val assets : List<DriverAsset>)

/**
 * Lists and downloads driver packages from the releases of GitHub repositories
 * @note The repositories of [defaultSources] were written from memory and could not be checked, a wrong one is reported as "not found" and can be replaced by adding the right repository
 */
object GpuDriverDownloader {
    /**
     * Downloads must outlive the dialog that started them
     */
    val ioScope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

    val defaultSources = listOf(
        DriverSource("Mr. Purple", "MrPurple666", "purple-turnip", DriverVendor.Turnip),
        DriverSource("Kimchi", "K11MCH1", "AdrenoToolsDrivers", DriverVendor.Turnip),
        DriverSource("Steve", "StevenMXZ", "freedreno_turnip-CI", DriverVendor.Turnip),
    )

    private const val ApiUrl = "https://api.github.com"
    private const val PreferencesName = "gpu_driver_sources"
    private const val CustomSourcesKey = "custom_sources"
    private const val MaxListingBytes = 4 * 1024 * 1024
    private const val MaxAssetBytes = 256L * 1024 * 1024 // Driver packages are a few tens of MB
    private const val MaxReleases = 30
    private const val BufferSize = 64 * 1024

    private val slugRegex = Regex("^(?:https?://github\\.com/)?([A-Za-z0-9_.-]{1,39})/([A-Za-z0-9_.-]{1,100}?)(?:\\.git)?(?:/.*)?$")

    /**
     * @return The built-in repositories followed by the ones the user added
     */
    fun getSources(context : Context) : List<DriverSource> {
        val stored = context.getSharedPreferences(PreferencesName, Context.MODE_PRIVATE).getStringSet(CustomSourcesKey, emptySet()) ?: emptySet()
        val custom = stored.sorted().mapNotNull { entry ->
            val (vendorName, slug) = entry.split(':', limit = 2).takeIf { it.size == 2 } ?: return@mapNotNull null
            val vendor = DriverVendor.values().firstOrNull { it.name == vendorName } ?: return@mapNotNull null
            parseSlug(slug)?.let { (owner, repo) -> DriverSource("$owner/$repo", owner, repo, vendor) }
        }
        return (defaultSources + custom).distinctBy { it.slug.lowercase() }
    }

    /**
     * Remembers a repository given as `owner/repo` or as a GitHub URL
     * @return The source, or null if the text isn't a valid GitHub repository
     */
    fun addCustomSource(context : Context, input : String, vendor : DriverVendor) : DriverSource? {
        val (owner, repo) = parseSlug(input.trim()) ?: return null
        val preferences = context.getSharedPreferences(PreferencesName, Context.MODE_PRIVATE)
        val stored = (preferences.getStringSet(CustomSourcesKey, emptySet()) ?: emptySet()).toMutableSet()
        stored.add("${vendor.name}:$owner/$repo")
        preferences.edit().putStringSet(CustomSourcesKey, stored).apply()
        return DriverSource("$owner/$repo", owner, repo, vendor)
    }

    private fun parseSlug(text : String) : Pair<String, String>? {
        val match = slugRegex.matchEntire(text) ?: return null
        val owner = match.groupValues[1]
        val repo = match.groupValues[2]
        if (owner.all { it == '.' } || repo.all { it == '.' })
            return null
        return owner to repo
    }

    private fun open(url : String) : HttpURLConnection {
        val connection = URL(url).openConnection() as HttpURLConnection
        connection.connectTimeout = 15_000
        connection.readTimeout = 30_000
        connection.setRequestProperty("User-Agent", "Strato-GpuDriverDownloader") // GitHub rejects API requests without one
        return connection
    }

    private fun readBounded(stream : InputStream, limit : Int) : String {
        val output = ByteArrayOutputStream()
        val buffer = ByteArray(BufferSize)
        stream.use {
            while (true) {
                val read = it.read(buffer)
                if (read < 0)
                    break
                if (output.size() + read > limit)
                    throw IOException("The answer of GitHub is too large")
                output.write(buffer, 0, read)
            }
        }
        return output.toString(Charsets.UTF_8.name())
    }

    /**
     * Lists the releases of a repository that carry at least one zip package
     */
    @Throws(IOException::class)
    fun fetchReleases(source : DriverSource) : List<DriverRelease> {
        val connection = open("$ApiUrl/repos/${source.owner}/${source.repo}/releases?per_page=$MaxReleases")
        connection.setRequestProperty("Accept", "application/vnd.github+json")

        try {
            when (val code = connection.responseCode) {
                HttpURLConnection.HTTP_OK -> {}
                HttpURLConnection.HTTP_NOT_FOUND -> throw IOException("Repository ${source.slug} not found")
                HttpURLConnection.HTTP_FORBIDDEN, 429 -> throw IOException("GitHub rate limit reached, try again later")
                else -> throw IOException("GitHub answered HTTP $code")
            }

            val body = readBounded(connection.inputStream, MaxListingBytes)
            return try {
                Json.parseToJsonElement(body).jsonArray.mapNotNull { parseRelease(it.jsonObject) }.filter { it.assets.isNotEmpty() }
            } catch (e : IllegalArgumentException) {
                throw IOException("Unexpected answer from GitHub")
            }
        } finally {
            connection.disconnect()
        }
    }

    private fun parseRelease(release : JsonObject) : DriverRelease? {
        if (release["draft"]?.jsonPrimitive?.booleanOrNull == true)
            return null

        val tag = release["tag_name"]?.jsonPrimitive?.contentOrNull ?: return null
        val title = release["name"]?.jsonPrimitive?.contentOrNull?.takeIf { it.isNotBlank() } ?: tag

        val assets = release["assets"]?.jsonArray?.mapNotNull { element ->
            val asset = element.jsonObject
            val name = asset["name"]?.jsonPrimitive?.contentOrNull ?: return@mapNotNull null
            val url = asset["browser_download_url"]?.jsonPrimitive?.contentOrNull ?: return@mapNotNull null
            if (!name.endsWith(".zip", ignoreCase = true))
                return@mapNotNull null
            DriverAsset(name, url, asset["size"]?.jsonPrimitive?.longOrNull ?: 0)
        } ?: emptyList()

        return DriverRelease(tag, title, assets)
    }

    /**
     * Release assets live under `https://github.com/<owner>/<repo>/releases/download/`, nothing else is downloaded
     */
    private fun isTrustedAssetUrl(source : DriverSource, url : String) = try {
        val parsed = URL(url)
        parsed.protocol == "https" && parsed.host == "github.com" && parsed.path.startsWith("/${source.owner}/${source.repo}/releases/download/", ignoreCase = true)
    } catch (e : IOException) {
        false
    }

    /**
     * Downloads a driver package to [target]
     * @param onProgress Called with the amount of bytes downloaded and the total size (0 if unknown)
     * @note [target] is deleted if the download fails
     */
    @Throws(IOException::class)
    fun download(source : DriverSource, asset : DriverAsset, target : File, onProgress : (Long, Long) -> Unit) {
        if (!isTrustedAssetUrl(source, asset.url))
            throw IOException("Untrusted download address")

        val connection = open(asset.url)
        try {
            if (connection.responseCode != HttpURLConnection.HTTP_OK)
                throw IOException("GitHub answered HTTP ${connection.responseCode}")

            // GitHub redirects release assets to its own storage, anything else is refused
            val finalHost = connection.url.host
            if (connection.url.protocol != "https" || !(finalHost == "github.com" || finalHost.endsWith(".githubusercontent.com")))
                throw IOException("Unexpected download redirect")

            val total = connection.contentLengthLong.takeIf { it > 0 } ?: asset.size
            if (total > MaxAssetBytes)
                throw IOException("The driver package is too large")

            target.parentFile?.mkdirs()
            var downloaded = 0L
            val buffer = ByteArray(BufferSize)
            connection.inputStream.use { input ->
                target.outputStream().buffered().use { output ->
                    while (true) {
                        val read = input.read(buffer)
                        if (read < 0)
                            break
                        downloaded += read
                        if (downloaded > MaxAssetBytes)
                            throw IOException("The driver package is too large")
                        output.write(buffer, 0, read)
                        onProgress(downloaded, total)
                    }
                }
            }

            if (connection.contentLengthLong > 0 && downloaded != connection.contentLengthLong)
                throw IOException("The download was incomplete")
        } catch (e : Exception) {
            target.delete()
            throw if (e is IOException) e else IOException(e.message ?: e.javaClass.simpleName, e)
        } finally {
            connection.disconnect()
        }
    }
}
