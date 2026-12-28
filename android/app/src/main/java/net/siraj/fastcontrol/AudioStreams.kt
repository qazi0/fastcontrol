package net.siraj.fastcontrol

import android.content.Context
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import okhttp3.HttpUrl.Companion.toHttpUrl
import okhttp3.OkHttpClient
import okhttp3.Request
import java.io.ByteArrayInputStream
import java.io.FilterInputStream
import java.util.concurrent.TimeUnit

/** Streams authenticated relay audio without buffering the full clip in JavaScript. */
class AudioStreams(context: Context) {
    private val appContext = context.applicationContext
    private val client: OkHttpClient = HttpClients.audio

    fun serve(request: WebResourceRequest): WebResourceResponse {
        if (request.method !in setOf("GET", "HEAD")) return unavailable(405)
        val uri = request.url
        val server = Store.servers(appContext).find { it.id == uri.getQueryParameter("server") }
            ?: return unavailable(404)
        val base = uri.getQueryParameter("base")?.trimEnd('/') ?: return unavailable(400)
        if (base !in server.urls.map { it.trimEnd('/') }) return unavailable(403)
        val path = uri.getQueryParameter("path") ?: return unavailable(400)
        var response: okhttp3.Response? = null
        return try {
            val url = base.toHttpUrl().newBuilder().addPathSegment("audio")
                .addQueryParameter("path", path).build()
            val builder = Request.Builder().url(url).method(request.method, null)
                .header("Authorization", "Bearer " + server.token)
            for (name in listOf("Range", "If-Range")) {
                request.requestHeaders.entries.find { it.key.equals(name, true) }?.let {
                    builder.header(name, it.value)
                }
            }
            val resp = RelayTLS.client(server, client).newCall(builder.build()).execute()
            response = resp
            val body = resp.body
            val mime = body?.contentType()?.toString()?.substringBefore(';') ?: ""
            if (resp.code !in setOf(200, 206) || !mime.startsWith("audio/") || body == null) {
                val code = if (resp.code in 400..599) resp.code else 502
                resp.close()
                response = null
                unavailable(code)
            } else {
                val headers = mutableMapOf("Cache-Control" to "no-store", "X-Content-Type-Options" to "nosniff")
                for (name in listOf("Content-Length", "Content-Range", "Accept-Ranges", "ETag", "Last-Modified")) {
                    resp.header(name)?.let { headers[name] = it }
                }
                // WebView closes the stream when playback, seeking or activity destruction ends the request.
                val start = resp.header("Content-Range")?.substringAfter("bytes ")
                    ?.substringBefore('-')?.toLongOrNull() ?: 0L
                val stream = object : FilterInputStream(body.byteStream()) {
                    private var leadingSkip = start
                    // WebView applies the requested range offset to intercepted streams too.
                    // The relay already sought there, so acknowledge that initial skip once.
                    override fun skip(count: Long): Long {
                        val covered = minOf(maxOf(0L, count), leadingSkip)
                        leadingSkip -= covered
                        return covered + if (count > covered) super.skip(count - covered) else 0L
                    }
                    override fun read(): Int { leadingSkip = 0; return super.read() }
                    override fun read(bytes: ByteArray, offset: Int, length: Int): Int {
                        leadingSkip = 0; return super.read(bytes, offset, length)
                    }
                    override fun close() {
                        try {
                            super.close()
                        } finally {
                            resp.close()
                        }
                    }
                }
                response = null
                WebResourceResponse(mime, null, resp.code, if (resp.code == 206) "Partial Content" else "OK",
                    headers, stream)
            }
        } catch (_: Exception) {
            runCatching { response?.close() }
            unavailable(502)
        }
    }

    private fun unavailable(code: Int) = WebResourceResponse("text/plain", "utf-8", code,
        "Audio Unavailable", mapOf("Cache-Control" to "no-store"), ByteArrayInputStream(ByteArray(0)))
}
