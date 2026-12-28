#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "types.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/evp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define BUNDLED_MODEL_NAME "ggml-base-q5_1.bin"
#define BUNDLED_MODEL_BYTES 59707625LL
#define BUNDLED_MODEL_SHA256 "422f1ae452ade6f30a004d7e5c6a43195e4433bc370bf23fac9cc591f01a8898"
#define BUNDLED_MODEL_URL "https://huggingface.co/ggerganov/whisper.cpp/resolve/5359861c739e955e79d9a303bcbc70fb988958b1/ggml-base-q5_1.bin"
#define PARAKEET_BIN "/Applications/LightDesk.app/Contents/MacOS/parakeet-ane"

struct SpeechManager {
    pthread_mutex_t mu;
    char home_dir[512];
    char bin[512];
    char model[128];
    char engine[32];
    char model_path[512];
    bool prefer_ane;
    bool busy;
    bool installing;
    int64_t progress;
    char install_error[256];
    bool has_install_thread;
    pthread_t install_thread;
    atomic_int stopping;
};

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void write_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static bool mkdir_p(const char *path, mode_t mode) {
    if (!path || path[0] == '\0') {
        return false;
    }
    char tmp[1024];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

static bool is_exec_file(const char *path) {
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && ((st.st_mode & 0111) != 0);
}

static bool is_reg_file(const char *path) {
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool is_dir_path(const char *path) {
    if (!path || path[0] == '\0') {
        return false;
    }
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool has_parakeet_model_dir(const char *dir) {
    if (!dir || dir[0] == '\0') {
        return false;
    }
    char p1[768];
    char p2[768];
    int n1 = snprintf(p1, sizeof(p1), "%s/parakeet_v3_vocab.json", dir);
    int n2 = snprintf(p2, sizeof(p2), "%s/parakeet_vocab.json", dir);
    bool has_vocab = (n1 > 0 && (size_t)n1 < sizeof(p1) && is_reg_file(p1)) ||
                     (n2 > 0 && (size_t)n2 < sizeof(p2) && is_reg_file(p2));
    if (!has_vocab) {
        return false;
    }
    static const char *const required_models[4] = {
        "Encoder.mlmodelc",
        "Decoder.mlmodelc",
        "JointDecisionv3.mlmodelc",
        "Preprocessor.mlmodelc"
    };
    for (size_t i = 0; i < 4; i++) {
        char mdir[768];
        int mn = snprintf(mdir, sizeof(mdir), "%s/%s", dir, required_models[i]);
        if (mn <= 0 || (size_t)mn >= sizeof(mdir) || !is_dir_path(mdir)) {
            return false;
        }
    }
    return true;
}

static bool valid_bundled_whisper_model(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != BUNDLED_MODEL_BYTES) {
        close(fd);
        return false;
    }
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    if (!md || EVP_DigestInit_ex(md, EVP_sha256(), NULL) != 1) {
        EVP_MD_CTX_free(md);
        close(fd);
        return false;
    }
    uint8_t buf[65536];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            EVP_MD_CTX_free(md);
            close(fd);
            return false;
        }
        if (n == 0) {
            break;
        }
        if (EVP_DigestUpdate(md, buf, (size_t)n) != 1) {
            EVP_MD_CTX_free(md);
            close(fd);
            return false;
        }
    }
    close(fd);

    unsigned char digest[32];
    unsigned int dlen = 0;
    int ok = EVP_DigestFinal_ex(md, digest, &dlen);
    EVP_MD_CTX_free(md);
    if (ok != 1 || dlen != 32) {
        return false;
    }

    char hex[65];
    static const char hc[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; i++) {
        hex[i * 2] = hc[(digest[i] >> 4) & 0x0Fu];
        hex[i * 2 + 1] = hc[digest[i] & 0x0Fu];
    }
    hex[64] = '\0';
    return strcmp(hex, BUNDLED_MODEL_SHA256) == 0;
}

static bool find_ggml_model_in_dir(const char *dir, char out_path[512], char out_name[96]) {
    DIR *dp = opendir(dir);
    if (!dp) {
        return false;
    }
    struct dirent *de = NULL;
    bool found = false;
    while ((de = readdir(dp)) != NULL) {
        const char *name = de->d_name;
        size_t nlen = strlen(name);
        if (nlen < 10) {
            continue;
        }
        if (strncmp(name, "ggml-", 5) != 0 || strcmp(name + nlen - 4, ".bin") != 0) {
            continue;
        }
        char full[512];
        int fn = snprintf(full, sizeof(full), "%s/%s", dir, name);
        if (fn <= 0 || (size_t)fn >= sizeof(full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 10 * 1024 * 1024) {
            snprintf(out_path, 512, "%s", full);
            size_t stem_len = nlen - 9; /* strip "ggml-" and ".bin" */
            if (stem_len >= 96) {
                stem_len = 95;
            }
            memcpy(out_name, name + 5, stem_len);
            out_name[stem_len] = '\0';
            found = true;
            break;
        }
    }
    closedir(dp);
    return found;
}

static void find_whisper_runtime(const char *home_dir, char out_bin[512]) {
    out_bin[0] = '\0';
    char bundled[512];
    int bn = snprintf(bundled, sizeof(bundled), "%s/.fastcontrol/speech/whisper-cli", home_dir);
    if (bn > 0 && (size_t)bn < sizeof(bundled) && is_exec_file(bundled)) {
        snprintf(out_bin, 512, "%s", bundled);
        return;
    }
    if (is_exec_file("/opt/homebrew/bin/whisper-cli")) {
        snprintf(out_bin, 512, "/opt/homebrew/bin/whisper-cli");
        return;
    }
    if (is_exec_file("/usr/local/bin/whisper-cli")) {
        snprintf(out_bin, 512, "/usr/local/bin/whisper-cli");
        return;
    }
}

static bool discover_whisper_runtime_and_model(
    const char *home_dir,
    char out_bin[512],
    char out_model_path[512],
    char out_model_name[128]
) {
    out_bin[0] = '\0';
    out_model_path[0] = '\0';
    out_model_name[0] = '\0';

    /* Priority A: Bundled whisper-cli + verified ggml-base-q5_1.bin */
    char bundled_bin[512];
    char bundled_model[512];
    int bn = snprintf(bundled_bin, sizeof(bundled_bin), "%s/.fastcontrol/speech/whisper-cli", home_dir);
    int mn = snprintf(bundled_model, sizeof(bundled_model), "%s/.fastcontrol/models/%s", home_dir, BUNDLED_MODEL_NAME);
    if (bn > 0 && (size_t)bn < sizeof(bundled_bin) &&
        mn > 0 && (size_t)mn < sizeof(bundled_model) &&
        is_exec_file(bundled_bin) && valid_bundled_whisper_model(bundled_model)) {
        snprintf(out_bin, 512, "%s", bundled_bin);
        snprintf(out_model_path, 512, "%s", bundled_model);
        snprintf(out_model_name, 128, "whisper.cpp:base-q5_1");
        return true;
    }

    /* Priority B: Homebrew / local whisper-cli + OpenSuperWhisper / local GGML models */
    char wbin[512];
    find_whisper_runtime(home_dir, wbin);
    if (wbin[0] == '\0') {
        return false;
    }

    char scan_dirs[4][512];
    snprintf(scan_dirs[0], sizeof(scan_dirs[0]), "%s/.fastcontrol/models", home_dir);
    snprintf(scan_dirs[1], sizeof(scan_dirs[1]), "%s/Library/Application Support/OpenSuperWhisper", home_dir);
    snprintf(scan_dirs[2], sizeof(scan_dirs[2]), "%s/Library/Application Support/superwhisper", home_dir);
    snprintf(scan_dirs[3], sizeof(scan_dirs[3]), "/opt/homebrew/share/whisper-cpp");

    for (size_t i = 0; i < 4; i++) {
        char mpath[512];
        char mstem[96];
        if (find_ggml_model_in_dir(scan_dirs[i], mpath, mstem)) {
            snprintf(out_bin, 512, "%s", wbin);
            snprintf(out_model_path, 512, "%s", mpath);
            snprintf(out_model_name, 128, "whisper.cpp:%s", mstem);
            return true;
        }
    }
    return false;
}

static void discover_locked(SpeechManager *sp) {
    sp->bin[0] = '\0';
    sp->model[0] = '\0';
    sp->engine[0] = '\0';
    sp->model_path[0] = '\0';

    /* Priority 1: Parakeet ANE (~46 ms Apple Neural Engine) */
    if (sp->prefer_ane && is_exec_file(PARAKEET_BIN)) {
        const char *rel_dirs[] = {
            "Library/Application Support/LightDesk/models/parakeet-ultra",
            "Library/Application Support/MachDesk/models/parakeet-ultra",
            "Library/Application Support/FluidAudio/Models/parakeet-ultra",
            "Library/Application Support/FluidAudio/Models/parakeet-tdt-0.6b-v3"
        };
        for (size_t i = 0; i < sizeof(rel_dirs) / sizeof(rel_dirs[0]); i++) {
            char dir[512];
            int dn = snprintf(dir, sizeof(dir), "%s/%s", sp->home_dir, rel_dirs[i]);
            if (dn > 0 && (size_t)dn < sizeof(dir) && has_parakeet_model_dir(dir)) {
                snprintf(sp->bin, sizeof(sp->bin), "%s", PARAKEET_BIN);
                snprintf(sp->engine, sizeof(sp->engine), "parakeet-ane");
                snprintf(sp->model, sizeof(sp->model), "parakeet-ane:v3");
                snprintf(sp->model_path, sizeof(sp->model_path), "%s", dir);
                return;
            }
        }
    }

    /* Priority 2 & 3: Bundled or Homebrew whisper-cli + GGML model */
    if (discover_whisper_runtime_and_model(sp->home_dir, sp->bin, sp->model_path, sp->model)) {
        snprintf(sp->engine, sizeof(sp->engine), "whispercpp");
    }
}

static bool available_locked(const SpeechManager *sp) {
    if (sp->bin[0] == '\0' || sp->model[0] == '\0') {
        return false;
    }
    if (!is_exec_file(sp->bin)) {
        return false;
    }
    if (strcmp(sp->engine, "parakeet-ane") == 0) {
        return has_parakeet_model_dir(sp->model_path);
    }
    if (strcmp(sp->engine, "whispercpp") == 0) {
        return is_reg_file(sp->model_path);
    }
    return true;
}

static bool compressed_voice_available(void) {
    return is_exec_file("/usr/bin/afconvert");
}

static char *build_capability_json_locked(const SpeechManager *sp, size_t *out_len) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return NULL;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    bool avail = available_locked(sp);
    char wbin[512];
    find_whisper_runtime(sp->home_dir, wbin);
    bool installable = avail || (wbin[0] != '\0');

    yyjson_mut_obj_add_bool(doc, root, "available", avail);
    yyjson_mut_obj_add_str(doc, root, "model", sp->model);
    yyjson_mut_obj_add_str(doc, root, "engine", sp->engine);
    yyjson_mut_obj_add_bool(doc, root, "installable", installable);
    yyjson_mut_obj_add_bool(doc, root, "installing", sp->installing);
    yyjson_mut_obj_add_int(doc, root, "progress", sp->progress);
    yyjson_mut_obj_add_str(doc, root, "error", sp->install_error);

    yyjson_mut_val *formats = yyjson_mut_arr(doc);
    yyjson_mut_arr_add_str(doc, formats, "wav");
    if (compressed_voice_available()) {
        yyjson_mut_arr_add_str(doc, formats, "aac");
    }
    yyjson_mut_obj_add_val(doc, root, "formats", formats);

    char *json = yyjson_mut_to_str(doc, out_len);
    yyjson_mut_doc_free(doc);
    return json;
}

static void set_json_error(HttpResponse *resp, int status, const char *msg, const char *extra_hdrs) {
    resp->status = status;
    snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    if (extra_hdrs) {
        snprintf(resp->extra_headers, sizeof(resp->extra_headers), "%s", extra_hdrs);
    } else {
        resp->extra_headers[0] = '\0';
    }
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        resp->body = NULL;
        resp->body_len = 0;
        resp->owns_body = false;
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "error", msg ? msg : "Internal Error");
    size_t len = 0;
    char *s = yyjson_mut_to_str(doc, &len);
    yyjson_mut_doc_free(doc);
    resp->body = (uint8_t *)s;
    resp->body_len = s ? len : 0;
    resp->owns_body = (s != NULL);
}

static bool validate_voice_header(const uint8_t *b, size_t len, int64_t total_size) {
    if (!b || len < 44 || total_size < 46 || (total_size % 2) != 0) {
        return false;
    }
    if (memcmp(b, "RIFF", 4) != 0 || memcmp(b + 8, "WAVE", 4) != 0 ||
        memcmp(b + 12, "fmt ", 4) != 0 || read_le32(b + 16) != 16u ||
        read_le16(b + 20) != 1u || read_le16(b + 22) != 1u ||
        read_le32(b + 24) != 16000u || read_le32(b + 28) != 32000u ||
        read_le16(b + 32) != 2u || read_le16(b + 34) != 16u ||
        memcmp(b + 36, "data", 4) != 0) {
        return false;
    }
    if ((int64_t)read_le32(b + 40) != total_size - 44 ||
        (int64_t)read_le32(b + 4) != total_size - 8) {
        return false;
    }
    return true;
}

static bool validate_voice_fmt_chunk(const uint8_t *fmt, size_t len) {
    if (!fmt || len < 16) {
        return false;
    }
    uint16_t typ = read_le16(fmt);
    if (typ == 0xFFFEu) {
        static const uint8_t pcm_guid[16] = {
            1, 0, 0, 0, 0, 0, 16, 0, 128, 0, 0, 170, 0, 56, 155, 113
        };
        if (len < 40 || memcmp(fmt + 24, pcm_guid, 16) != 0) {
            return false;
        }
    } else if (typ != 1u) {
        return false;
    }
    if (read_le16(fmt + 2) != 1u || read_le32(fmt + 4) != 16000u ||
        read_le32(fmt + 8) != 32000u || read_le16(fmt + 12) != 2u ||
        read_le16(fmt + 14) != 16u) {
        return false;
    }
    return true;
}

static bool canonicalize_wav_file(const char *path, int64_t *out_bytes) {
    int in_fd = open(path, O_RDONLY | O_CLOEXEC);
    if (in_fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(in_fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 44) {
        close(in_fd);
        return false;
    }
    int64_t fsize = (int64_t)st.st_size;

    uint8_t header[12];
    if (pread(in_fd, header, 12, 0) != 12 ||
        memcmp(header, "RIFF", 4) != 0 || memcmp(header + 8, "WAVE", 4) != 0 ||
        (int64_t)read_le32(header + 4) != fsize - 8) {
        close(in_fd);
        return false;
    }

    uint8_t fmt_buf[40];
    size_t fmt_len = 0;
    bool has_fmt = false;
    int64_t data_at = 0;
    int64_t data_size = 0;

    for (int64_t at = 12; at < fsize;) {
        uint8_t chunk[8];
        if (at + 8 > fsize || pread(in_fd, chunk, 8, (off_t)at) != 8) {
            close(in_fd);
            return false;
        }
        int64_t csize = (int64_t)read_le32(chunk + 4);
        int64_t end = at + 8 + csize;
        if (csize < 0 || end > fsize) {
            close(in_fd);
            return false;
        }
        if (memcmp(chunk, "fmt ", 4) == 0) {
            if (has_fmt || csize < 16) {
                close(in_fd);
                return false;
            }
            fmt_len = (csize > 40) ? 40u : (size_t)csize;
            if (pread(in_fd, fmt_buf, fmt_len, (off_t)(at + 8)) != (ssize_t)fmt_len) {
                close(in_fd);
                return false;
            }
            has_fmt = true;
        } else if (memcmp(chunk, "data", 4) == 0) {
            if (data_at != 0) {
                close(in_fd);
                return false;
            }
            data_at = at + 8;
            data_size = csize;
        }
        at = end + (csize & 1);
        if (at > fsize) {
            close(in_fd);
            return false;
        }
    }

    if (!has_fmt || data_at == 0 || data_size <= 0 || (data_size % 2) != 0 ||
        !validate_voice_fmt_chunk(fmt_buf, fmt_len)) {
        close(in_fd);
        return false;
    }

    uint8_t canonical[44];
    memcpy(canonical, "RIFF", 4);
    write_le32(canonical + 4, (uint32_t)(data_size + 36));
    memcpy(canonical + 8, "WAVEfmt ", 8);
    write_le32(canonical + 16, 16u);
    memcpy(canonical + 20, fmt_buf, 16);
    write_le16(canonical + 20, 1u);
    memcpy(canonical + 36, "data", 4);
    write_le32(canonical + 40, (uint32_t)data_size);
    if (!validate_voice_header(canonical, 44, data_size + 44)) {
        close(in_fd);
        return false;
    }

    char tmp_path[768];
    int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.pcm.XXXXXX", path);
    if (tn <= 0 || (size_t)tn >= sizeof(tmp_path)) {
        close(in_fd);
        return false;
    }
    int out_fd = mkstemp(tmp_path);
    if (out_fd < 0) {
        close(in_fd);
        return false;
    }
    (void)fchmod(out_fd, 0600);

    bool ok = (write(out_fd, canonical, 44) == 44);
    uint8_t cpbuf[32768];
    int64_t rem = data_size;
    int64_t off = data_at;
    while (ok && rem > 0) {
        size_t want = rem > (int64_t)sizeof(cpbuf) ? sizeof(cpbuf) : (size_t)rem;
        ssize_t r = pread(in_fd, cpbuf, want, (off_t)off);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) {
                continue;
            }
            ok = false;
            break;
        }
        ssize_t w_off = 0;
        while (w_off < r) {
            ssize_t w = write(out_fd, cpbuf + w_off, (size_t)(r - w_off));
            if (w <= 0) {
                if (w < 0 && errno == EINTR) {
                    continue;
                }
                ok = false;
                break;
            }
            w_off += w;
        }
        rem -= r;
        off += r;
    }

    close(in_fd);
    if (close(out_fd) != 0) {
        ok = false;
    }
    if (!ok || rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return false;
    }
    if (out_bytes) {
        *out_bytes = data_size + 44;
    }
    return true;
}

static int run_spawn_process(
    char *const argv[],
    uint64_t timeout_ms,
    StrBuf *stdout_out,
    bool *timed_out,
    void (*poll_cb)(void *ctx),
    void *poll_ctx,
    const atomic_int *stop_flag
) {
    if (timed_out) {
        *timed_out = false;
    }
    int pipefd[2] = {-1, -1};
    if (stdout_out) {
        if (pipe(pipefd) != 0) {
            return -1;
        }
        (void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
        int fl = fcntl(pipefd[0], F_GETFL, 0);
        if (fl >= 0) {
            (void)fcntl(pipefd[0], F_SETFL, fl | O_NONBLOCK);
        }
    }

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        if (pipefd[0] >= 0) { close(pipefd[0]); close(pipefd[1]); }
        return -1;
    }
    if (posix_spawnattr_init(&attr) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        if (pipefd[0] >= 0) { close(pipefd[0]); close(pipefd[1]); }
        return -1;
    }

    (void)posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (stdout_out) {
        (void)posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
        (void)posix_spawn_file_actions_addclose(&actions, pipefd[0]);
        (void)posix_spawn_file_actions_addclose(&actions, pipefd[1]);
    } else {
        (void)posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    }
    (void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    (void)posix_spawnattr_setflags(&attr, flags);
    (void)posix_spawnattr_setpgroup(&attr, 0);

    pid_t pid = -1;
    int rc = posix_spawn(&pid, argv[0], &actions, &attr, argv, environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);

    if (pipefd[1] >= 0) {
        close(pipefd[1]);
    }
    if (rc != 0 || pid <= 0) {
        if (pipefd[0] >= 0) {
            close(pipefd[0]);
        }
        return -1;
    }

    bool has_deadline = (timeout_ms > 0u);
    uint64_t deadline = has_deadline ? (monotonic_ms() + timeout_ms) : 0u;
    bool child_exited = false;
    int wstatus = 0;
    bool pipe_eof = (pipefd[0] < 0);

    for (;;) {
        if (!pipe_eof) {
            struct pollfd pfd;
            pfd.fd = pipefd[0];
            pfd.events = POLLIN;
            pfd.revents = 0;
            int pr = poll(&pfd, 1, 50);
            if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
                char buf[4096];
                for (;;) {
                    ssize_t n = read(pipefd[0], buf, sizeof(buf));
                    if (n > 0) {
                        if (stdout_out->len + (size_t)n <= 1024u * 1024u) {
                            (void)strbuf_append(stdout_out, buf, (size_t)n);
                        }
                    } else if (n == 0) {
                        pipe_eof = true;
                        break;
                    } else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            break;
                        }
                        if (errno == EINTR) {
                            continue;
                        }
                        pipe_eof = true;
                        break;
                    }
                }
            }
        } else if (!child_exited) {
            struct timespec ts = {0, 50000000L}; /* 50 ms */
            nanosleep(&ts, NULL);
        }

        if (poll_cb) {
            poll_cb(poll_ctx);
        }

        if (!child_exited) {
            pid_t wr = waitpid(pid, &wstatus, WNOHANG);
            if (wr == pid) {
                child_exited = true;
            } else if (wr < 0 && errno == ECHILD) {
                child_exited = true;
            }
        }

        if (child_exited && pipe_eof) {
            break;
        }

        bool expired = has_deadline && (monotonic_ms() >= deadline);
        bool stopping_now = (stop_flag && atomic_load_explicit(stop_flag, memory_order_acquire) != 0);
        if (expired || stopping_now) {
            if (timed_out && expired) {
                *timed_out = true;
            }
            (void)kill(-pid, SIGTERM);
            struct timespec ts = {0, 100000000L};
            nanosleep(&ts, NULL);
            (void)kill(-pid, SIGKILL);
            while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {
            }
            if (pipefd[0] >= 0) {
                close(pipefd[0]);
            }
            return -1;
        }
    }

    if (pipefd[0] >= 0) {
        close(pipefd[0]);
    }
    if (WIFEXITED(wstatus)) {
        return WEXITSTATUS(wstatus);
    }
    return -1;
}

static void trim_whitespace_inplace(char *s) {
    if (!s) {
        return;
    }
    size_t len = strlen(s);
    size_t start = 0;
    while (start < len && isspace((unsigned char)s[start])) {
        start++;
    }
    size_t end = len;
    while (end > start && isspace((unsigned char)s[end - 1])) {
        end--;
    }
    if (start > 0 && end > start) {
        memmove(s, s + start, end - start);
    }
    s[end - start] = '\0';
}

typedef struct DownloadPollCtx {
    SpeechManager *sp;
    const char *part_path;
} DownloadPollCtx;

static void download_progress_poll(void *vctx) {
    DownloadPollCtx *ctx = (DownloadPollCtx *)vctx;
    struct stat st;
    if (stat(ctx->part_path, &st) == 0 && st.st_size > 0) {
        int64_t pct = (int64_t)st.st_size * 95 / BUNDLED_MODEL_BYTES;
        if (pct > 95) {
            pct = 95;
        }
        pthread_mutex_lock(&ctx->sp->mu);
        if (pct > ctx->sp->progress) {
            ctx->sp->progress = pct;
        }
        pthread_mutex_unlock(&ctx->sp->mu);
    }
}

static RelayStatus install_model_worker(SpeechManager *sp, char *err_buf, size_t err_cap) {
    char runtime[512];
    find_whisper_runtime(sp->home_dir, runtime);
    if (runtime[0] == '\0') {
        snprintf(err_buf, err_cap, "Speech Runtime Is Missing. Update fastcontrol On This Computer");
        return STATUS_ERR_NOT_FOUND;
    }

    char models_dir[512];
    snprintf(models_dir, sizeof(models_dir), "%s/.fastcontrol/models", sp->home_dir);
    if (!mkdir_p(models_dir, 0700)) {
        snprintf(err_buf, err_cap, "Could Not Create The Speech Model Folder");
        return STATUS_ERR_IO;
    }

    char target[768];
    snprintf(target, sizeof(target), "%s/%s", models_dir, BUNDLED_MODEL_NAME);

    char model_to_warm[768];
    char part_path[768];
    part_path[0] = '\0';
    bool downloaded = false;

    if (valid_bundled_whisper_model(target)) {
        snprintf(model_to_warm, sizeof(model_to_warm), "%s", target);
    } else {
        snprintf(part_path, sizeof(part_path), "%s/model-download-XXXXXX", models_dir);
        int pfd = mkstemp(part_path);
        if (pfd < 0) {
            snprintf(err_buf, err_cap, "Could Not Save The Speech Model");
            return STATUS_ERR_IO;
        }
        (void)fchmod(pfd, 0600);
        close(pfd);

        char arg_curl[] = "/usr/bin/curl";
        char arg_fl[] = "-fL";
        char arg_s[] = "-sS";
        char arg_retry[] = "--retry";
        char arg_3[] = "3";
        char arg_maxt[] = "--max-time";
        char arg_600[] = "600";
        char arg_out[] = "--output";
        char arg_url[] = BUNDLED_MODEL_URL;
        char *argv[] = {
            arg_curl, arg_fl, arg_s, arg_retry, arg_3,
            arg_maxt, arg_600, arg_out, part_path, arg_url, NULL
        };

        DownloadPollCtx dctx;
        dctx.sp = sp;
        dctx.part_path = part_path;
        bool timed_out = false;
        int rc = run_spawn_process(argv, 600000u, NULL, &timed_out, download_progress_poll, &dctx, &sp->stopping);
        if (rc != 0) {
            unlink(part_path);
            snprintf(err_buf, err_cap, "Could Not Download The Speech Model. Check This Computer's Internet Connection");
            return STATUS_ERR_IO;
        }

        struct stat st;
        if (stat(part_path, &st) != 0 || st.st_size != BUNDLED_MODEL_BYTES) {
            unlink(part_path);
            snprintf(err_buf, err_cap, "Speech Model Download Was Incomplete. Try Again");
            return STATUS_ERR_IO;
        }
        if (!valid_bundled_whisper_model(part_path)) {
            unlink(part_path);
            snprintf(err_buf, err_cap, "Speech Model Checksum Failed. Try Again");
            return STATUS_ERR_IO;
        }
        snprintf(model_to_warm, sizeof(model_to_warm), "%s", part_path);
        downloaded = true;
    }

    pthread_mutex_lock(&sp->mu);
    sp->progress = 96;
    pthread_mutex_unlock(&sp->mu);

    /* Warm speech model with 1 second of 16 kHz mono silence */
    char check_wav[768];
    snprintf(check_wav, sizeof(check_wav), "%s/speech-check-XXXXXX", models_dir);
    int wfd = mkstemp(check_wav);
    if (wfd < 0) {
        if (downloaded) unlink(part_path);
        snprintf(err_buf, err_cap, "Could Not Prepare The Speech Model");
        return STATUS_ERR_IO;
    }
    (void)fchmod(wfd, 0600);
    size_t wav_len = 44u + 32000u;
    uint8_t *wav = (uint8_t *)calloc(1, wav_len);
    if (!wav) {
        close(wfd);
        unlink(check_wav);
        if (downloaded) unlink(part_path);
        snprintf(err_buf, err_cap, "Out Of Memory");
        return STATUS_ERR_NOMEM;
    }
    memcpy(wav, "RIFF", 4);
    write_le32(wav + 4, (uint32_t)(wav_len - 8));
    memcpy(wav + 8, "WAVEfmt ", 8);
    write_le32(wav + 16, 16u);
    write_le16(wav + 20, 1u);
    write_le16(wav + 22, 1u);
    write_le32(wav + 24, 16000u);
    write_le32(wav + 28, 32000u);
    write_le16(wav + 32, 2u);
    write_le16(wav + 34, 16u);
    memcpy(wav + 36, "data", 4);
    write_le32(wav + 40, 32000u);
    ssize_t written = write(wfd, wav, wav_len);
    free(wav);
    if (close(wfd) != 0 || written != (ssize_t)wav_len) {
        unlink(check_wav);
        if (downloaded) unlink(part_path);
        snprintf(err_buf, err_cap, "Could Not Prepare The Speech Model");
        return STATUS_ERR_IO;
    }

    char arg_m[] = "--model";
    char arg_f[] = "--file";
    char arg_l[] = "--language";
    char arg_auto[] = "auto";
    char arg_t[] = "--threads";
    char arg_4[] = "4";
    char arg_bs[] = "--beam-size";
    char arg_1[] = "1";
    char arg_bo[] = "--best-of";
    char arg_nt[] = "--no-timestamps";
    char arg_np[] = "--no-prints";
    char arg_ot[] = "--output-txt";
    char arg_of[] = "--output-file";
    char *warm_argv[] = {
        runtime, arg_m, model_to_warm, arg_f, check_wav, arg_l, arg_auto,
        arg_t, arg_4, arg_bs, arg_1, arg_bo, arg_1, arg_nt, arg_np,
        arg_ot, arg_of, check_wav, NULL
    };

    char check_txt[800];
    snprintf(check_txt, sizeof(check_txt), "%s.txt", check_wav);
    bool warm_to = false;
    int wrc = run_spawn_process(warm_argv, 90000u, NULL, &warm_to, NULL, NULL, &sp->stopping);
    bool has_txt = is_reg_file(check_txt);
    unlink(check_wav);
    unlink(check_txt);

    if (wrc != 0 || !has_txt) {
        if (downloaded) unlink(part_path);
        snprintf(err_buf, err_cap, "Speech Model Validation Failed. Try Again");
        return STATUS_ERR_IO;
    }

    if (downloaded && rename(part_path, target) != 0) {
        unlink(part_path);
        snprintf(err_buf, err_cap, "Could Not Install The Speech Model");
        return STATUS_ERR_IO;
    }

    pthread_mutex_lock(&sp->mu);
    discover_locked(sp);
    bool ready = available_locked(sp);
    if (ready) {
        sp->progress = 100;
    }
    pthread_mutex_unlock(&sp->mu);

    if (!ready) {
        snprintf(err_buf, err_cap, "Speech Model Setup Failed. Try Again");
        return STATUS_ERR_IO;
    }
    return STATUS_OK;
}

static void *install_thread_main(void *arg) {
    SpeechManager *sp = (SpeechManager *)arg;
    char err_msg[256];
    err_msg[0] = '\0';
    RelayStatus st = install_model_worker(sp, err_msg, sizeof(err_msg));
    pthread_mutex_lock(&sp->mu);
    sp->installing = false;
    if (st != STATUS_OK) {
        snprintf(sp->install_error, sizeof(sp->install_error), "%s", err_msg);
    }
    pthread_mutex_unlock(&sp->mu);
    return NULL;
}

static void sweep_stale_voice_recordings(const char *home_dir) {
    if (!home_dir || home_dir[0] == '\0') {
        return;
    }
    char voice_dir[640];
    int vn = snprintf(voice_dir, sizeof(voice_dir), "%s/.fastcontrol/voice", home_dir);
    if (vn <= 0 || (size_t)vn >= sizeof(voice_dir)) {
        return;
    }
    DIR *dp = opendir(voice_dir);
    if (!dp) {
        return;
    }
    time_t now = time(NULL);
    struct dirent *de = NULL;
    while ((de = readdir(dp)) != NULL) {
        const char *name = de->d_name;
        if (strncmp(name, "recording-", 10) != 0) {
            continue;
        }
        char full[768];
        int fn = snprintf(full, sizeof(full), "%s/%s", voice_dir, name);
        if (fn <= 0 || (size_t)fn >= sizeof(full)) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) == 0 && S_ISREG(st.st_mode)) {
            if (now > st.st_mtime && (now - st.st_mtime) > (time_t)3600) {
                (void)unlink(full);
            }
        }
    }
    closedir(dp);
}

SpeechManager *speech_create(const char *home_dir) {
    SpeechManager *sp = (SpeechManager *)calloc(1, sizeof(*sp));
    if (!sp) {
        return NULL;
    }
    pthread_mutex_init(&sp->mu, NULL);
    atomic_init(&sp->stopping, 0);
    const char *h = (home_dir && home_dir[0] != '\0') ? home_dir : getenv("HOME");
    if (!h || h[0] == '\0') {
        h = "/tmp";
    }
    snprintf(sp->home_dir, sizeof(sp->home_dir), "%s", h);

    sweep_stale_voice_recordings(sp->home_dir);

    const char *env_engine = getenv("FASTCONTROL_SPEECH_ENGINE");
    sp->prefer_ane = !(env_engine && strcmp(env_engine, "whispercpp") == 0);

    pthread_mutex_lock(&sp->mu);
    discover_locked(sp);
    pthread_mutex_unlock(&sp->mu);
    return sp;
}

void speech_begin_shutdown(SpeechManager *sp) {
    if (!sp) {
        return;
    }
    atomic_store_explicit(&sp->stopping, 1, memory_order_release);
}

void speech_destroy(SpeechManager *sp) {
    if (!sp) {
        return;
    }
    speech_begin_shutdown(sp);
    pthread_t th;
    bool join_it = false;
    pthread_mutex_lock(&sp->mu);
    if (sp->has_install_thread) {
        th = sp->install_thread;
        sp->has_install_thread = false;
        join_it = true;
    }
    pthread_mutex_unlock(&sp->mu);
    if (join_it) {
        pthread_join(th, NULL);
    }
    pthread_mutex_destroy(&sp->mu);
    free(sp);
}

char *speech_status_json(SpeechManager *sp, size_t *out_len) {
    if (!sp) {
        return NULL;
    }
    pthread_mutex_lock(&sp->mu);
    char *json = build_capability_json_locked(sp, out_len);
    pthread_mutex_unlock(&sp->mu);
    return json;
}

RelayStatus speech_install_sync(SpeechManager *sp, char *err_buf, size_t err_cap) {
    if (!sp) {
        return STATUS_ERR_INVALID;
    }
    char local_err[256];
    local_err[0] = '\0';

    pthread_mutex_lock(&sp->mu);
    if (available_locked(sp)) {
        pthread_mutex_unlock(&sp->mu);
        return STATUS_OK;
    }
    if (sp->installing) {
        pthread_mutex_unlock(&sp->mu);
        if (err_buf && err_cap > 0) {
            snprintf(err_buf, err_cap, "Speech Model Installation Is Already Running");
        }
        return STATUS_ERR_BUSY;
    }
    sp->installing = true;
    sp->progress = 0;
    sp->install_error[0] = '\0';
    pthread_mutex_unlock(&sp->mu);

    RelayStatus st = install_model_worker(sp, local_err, sizeof(local_err));

    pthread_mutex_lock(&sp->mu);
    sp->installing = false;
    if (st != STATUS_OK) {
        snprintf(sp->install_error, sizeof(sp->install_error), "%s", local_err);
    }
    pthread_mutex_unlock(&sp->mu);

    if (st != STATUS_OK && err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "%s", local_err);
    }
    return st;
}

void speech_handle_install(SpeechManager *sp, const HttpRequest *req, HttpResponse *resp) {
    if (!sp || !req || !resp) {
        return;
    }
    if (strcmp(req->method, "GET") == 0) {
        size_t len = 0;
        char *json = speech_status_json(sp, &len);
        resp->status = 200;
        snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
        resp->extra_headers[0] = '\0';
        resp->body = (uint8_t *)json;
        resp->body_len = json ? len : 0;
        resp->owns_body = (json != NULL);
        return;
    }
    if (strcmp(req->method, "POST") != 0) {
        set_json_error(resp, 405, "Use GET or POST", "Allow: GET, POST\r\n");
        return;
    }

    pthread_mutex_lock(&sp->mu);
    if (available_locked(sp)) {
        size_t len = 0;
        char *json = build_capability_json_locked(sp, &len);
        pthread_mutex_unlock(&sp->mu);
        resp->status = 200;
        snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
        resp->extra_headers[0] = '\0';
        resp->body = (uint8_t *)json;
        resp->body_len = json ? len : 0;
        resp->owns_body = (json != NULL);
        return;
    }

    if (!sp->installing) {
        char wbin[512];
        find_whisper_runtime(sp->home_dir, wbin);
        if (wbin[0] == '\0') {
            pthread_mutex_unlock(&sp->mu);
            set_json_error(resp, 503, "Speech Runtime Is Missing. Update fastcontrol On This Computer", NULL);
            return;
        }
        /* Join any previously completed install thread before starting a new one */
        if (sp->has_install_thread) {
            pthread_t prev = sp->install_thread;
            sp->has_install_thread = false;
            pthread_mutex_unlock(&sp->mu);
            pthread_join(prev, NULL);
            pthread_mutex_lock(&sp->mu);
        }
        sp->installing = true;
        sp->progress = 0;
        sp->install_error[0] = '\0';
        if (pthread_create(&sp->install_thread, NULL, install_thread_main, sp) == 0) {
            sp->has_install_thread = true;
        } else {
            sp->installing = false;
            snprintf(sp->install_error, sizeof(sp->install_error), "Could Not Start Speech Installation");
        }
    }

    size_t len = 0;
    char *json = build_capability_json_locked(sp, &len);
    pthread_mutex_unlock(&sp->mu);
    resp->status = 202;
    snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    resp->extra_headers[0] = '\0';
    resp->body = (uint8_t *)json;
    resp->body_len = json ? len : 0;
    resp->owns_body = (json != NULL);
}

static void parse_ct_base(const char *raw, char out[64]) {
    out[0] = '\0';
    if (!raw) {
        return;
    }
    while (*raw == ' ' || *raw == '\t') {
        raw++;
    }
    size_t j = 0;
    while (*raw != '\0' && *raw != ';' && j + 1 < 64) {
        out[j++] = (char)tolower((unsigned char)*raw);
        raw++;
    }
    while (j > 0 && (out[j - 1] == ' ' || out[j - 1] == '\t')) {
        j--;
    }
    out[j] = '\0';
}

static int run_whisper_transcribe(
    const char *wbin,
    const char *wmodel_path,
    const char *audio_path,
    uint64_t timeout_ms,
    const atomic_int *stopping,
    char txt_path[800],
    StrBuf *text_buf,
    bool *out_timed_out,
    bool *out_read_failed
) {
    if (out_read_failed) {
        *out_read_failed = false;
    }
    char bin_buf[512];
    char model_buf[512];
    char arg_audio[768];
    snprintf(bin_buf, sizeof(bin_buf), "%s", wbin);
    snprintf(model_buf, sizeof(model_buf), "%s", wmodel_path);
    snprintf(arg_audio, sizeof(arg_audio), "%s", audio_path);
    snprintf(txt_path, 800, "%s.txt", audio_path);

    char arg_m[] = "--model";
    char arg_f[] = "--file";
    char arg_l[] = "--language";
    char arg_auto[] = "auto";
    char arg_t[] = "--threads";
    char arg_4[] = "4";
    char arg_bs[] = "--beam-size";
    char arg_1[] = "1";
    char arg_bo[] = "--best-of";
    char arg_nt[] = "--no-timestamps";
    char arg_np[] = "--no-prints";
    char arg_ot[] = "--output-txt";
    char arg_of[] = "--output-file";
    char *argv[] = {
        bin_buf, arg_m, model_buf, arg_f, arg_audio, arg_l, arg_auto,
        arg_t, arg_4, arg_bs, arg_1, arg_bo, arg_1, arg_nt, arg_np,
        arg_ot, arg_of, arg_audio, NULL
    };

    int rc = run_spawn_process(argv, timeout_ms, NULL, out_timed_out, NULL, NULL, stopping);
    if (rc == 0) {
        uint8_t *file_data = NULL;
        size_t file_len = 0;
        if (!read_file_bounded(txt_path, 1024u * 1024u, &file_data, &file_len)) {
            if (out_read_failed) {
                *out_read_failed = true;
            }
            return -1;
        }
        (void)strbuf_append(text_buf, file_data, file_len);
        free(file_data);
    }
    return rc;
}

void speech_handle_transcribe(SpeechManager *sp, const HttpRequest *req, HttpResponse *resp) {
    if (!sp || !req || !resp) {
        return;
    }
    if (strcmp(req->method, "GET") == 0) {
        size_t len = 0;
        char *json = speech_status_json(sp, &len);
        resp->status = 200;
        snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
        resp->extra_headers[0] = '\0';
        resp->body = (uint8_t *)json;
        resp->body_len = json ? len : 0;
        resp->owns_body = (json != NULL);
        return;
    }
    if (strcmp(req->method, "POST") != 0) {
        set_json_error(resp, 405, "Use GET or POST", "Allow: GET, POST\r\n");
        return;
    }

    char bin[512];
    char model[128];
    char engine[32];
    char model_path[512];
    char home_dir[512];

    pthread_mutex_lock(&sp->mu);
    bool avail = available_locked(sp);
    snprintf(bin, sizeof(bin), "%s", sp->bin);
    snprintf(model, sizeof(model), "%s", sp->model);
    snprintf(engine, sizeof(engine), "%s", sp->engine);
    snprintf(model_path, sizeof(model_path), "%s", sp->model_path);
    snprintf(home_dir, sizeof(home_dir), "%s", sp->home_dir);
    pthread_mutex_unlock(&sp->mu);

    if (!avail || bin[0] == '\0' || model[0] == '\0') {
        set_json_error(resp, 503, "No Local Speech Model On This Mac", NULL);
        return;
    }

    char base_ct[64];
    parse_ct_base(req->content_type, base_ct);
    bool compressed = (strcmp(base_ct, "audio/mp4") == 0);
    if (strcmp(base_ct, "audio/wav") != 0 && !compressed) {
        set_json_error(resp, 415, "Send WAV or AAC Audio", NULL);
        return;
    }

    pthread_mutex_lock(&sp->mu);
    if (sp->busy) {
        pthread_mutex_unlock(&sp->mu);
        set_json_error(resp, 429, "This Mac Is Transcribing Another Recording", "Retry-After: 2\r\n");
        return;
    }
    sp->busy = true;
    pthread_mutex_unlock(&sp->mu);

    char raw_path[768];
    char wav_path[768];
    char txt_path[800];
    raw_path[0] = '\0';
    wav_path[0] = '\0';
    txt_path[0] = '\0';

    if (compressed && !compressed_voice_available()) {
        set_json_error(resp, 415, "Compressed Voice Is Unavailable On This Computer", NULL);
        goto cleanup;
    }

    if (!compressed) {
        if (!req->body || !validate_voice_header(req->body, req->body_len, (int64_t)req->body_len)) {
            set_json_error(resp, 400, "Record Mono PCM Audio at 16 kHz", NULL);
            goto cleanup;
        }
    } else {
        if (!req->body || req->body_len < 12 || memcmp(req->body + 4, "ftyp", 4) != 0) {
            set_json_error(resp, 400, "Invalid AAC Recording", NULL);
            goto cleanup;
        }
    }

    char voice_dir[640];
    snprintf(voice_dir, sizeof(voice_dir), "%s/.fastcontrol/voice", home_dir);
    if (!mkdir_p(voice_dir, 0700)) {
        set_json_error(resp, 500, "Could Not Save Recording", NULL);
        goto cleanup;
    }

    char uuid_str[37];
    random_uuid(uuid_str);
    snprintf(raw_path, sizeof(raw_path), "%s/recording-%s%s", voice_dir, uuid_str, compressed ? ".m4a" : ".wav");

    int rfd = open(raw_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (rfd < 0) {
        raw_path[0] = '\0';
        set_json_error(resp, 500, "Could Not Save Recording", NULL);
        goto cleanup;
    }
    size_t wpos = 0;
    while (wpos < req->body_len) {
        ssize_t n = write(rfd, req->body + wpos, req->body_len - wpos);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(rfd);
            set_json_error(resp, 500, "Could Not Save Recording", NULL);
            goto cleanup;
        }
        wpos += (size_t)n;
    }
    if (close(rfd) != 0) {
        set_json_error(resp, 500, "Could Not Save Recording", NULL);
        goto cleanup;
    }

    int64_t upload_bytes = (int64_t)req->body_len;
    int64_t audio_bytes = upload_bytes;
    const char *audio_path = raw_path;

    if (compressed) {
        snprintf(wav_path, sizeof(wav_path), "%s.wav", raw_path);
        char arg_af[] = "/usr/bin/afconvert";
        char arg_f[] = "-f";
        char arg_wave[] = "WAVE";
        char arg_d[] = "-d";
        char arg_lei[] = "LEI16@16000";
        char arg_c[] = "-c";
        char arg_1[] = "1";
        char *dec_argv[] = {arg_af, arg_f, arg_wave, arg_d, arg_lei, arg_c, arg_1, raw_path, wav_path, NULL};
        bool dec_to = false;
        int drc = run_spawn_process(dec_argv, 0u, NULL, &dec_to, NULL, NULL, &sp->stopping);
        if (drc != 0 || !canonicalize_wav_file(wav_path, &audio_bytes)) {
            set_json_error(resp, 400, "Could Not Decode The Recording", NULL);
            goto cleanup;
        }
        audio_path = wav_path;
    }

    uint64_t start_ms = monotonic_ms();
    StrBuf text_buf;
    strbuf_init(&text_buf);
    bool proc_timed_out = false;
    bool read_failed = false;
    int rc = -1;

    if (strcmp(engine, "parakeet-ane") == 0) {
        char arg_audio[768];
        snprintf(arg_audio, sizeof(arg_audio), "%s", audio_path);
        char arg_mdir[] = "--model-dir";
        char *argv[] = {bin, arg_audio, arg_mdir, model_path, NULL};
        rc = run_spawn_process(argv, 0u, &text_buf, &proc_timed_out, NULL, NULL, &sp->stopping);
        if (rc != 0 && atomic_load_explicit(&sp->stopping, memory_order_acquire) == 0) {
            /* Automatic single fallback to bundled/Homebrew whisper-cli if installed */
            char fb_bin[512];
            char fb_model_path[512];
            char fb_model_name[128];
            if (discover_whisper_runtime_and_model(home_dir, fb_bin, fb_model_path, fb_model_name)) {
                text_buf.len = 0;
                if (text_buf.data) {
                    text_buf.data[0] = '\0';
                }
                proc_timed_out = false;
                read_failed = false;
                rc = run_whisper_transcribe(
                    fb_bin, fb_model_path, audio_path, 0u,
                    &sp->stopping, txt_path, &text_buf, &proc_timed_out, &read_failed
                );
                if (rc == 0) {
                    snprintf(engine, sizeof(engine), "whispercpp");
                    snprintf(model, sizeof(model), "%s", fb_model_name);
                }
            }
        }
    } else {
        rc = run_whisper_transcribe(
            bin, model_path, audio_path, 0u,
            &sp->stopping, txt_path, &text_buf, &proc_timed_out, &read_failed
        );
    }

    if (read_failed) {
        strbuf_free(&text_buf);
        set_json_error(resp, 502, "Could Not Read The Transcript", NULL);
        goto cleanup;
    }

    if (rc != 0) {
        strbuf_free(&text_buf);
        if (proc_timed_out) {
            set_json_error(resp, 504, "Transcription Was Interrupted. Your Recording Can Be Retried", NULL);
        } else {
            set_json_error(resp, 502, "Transcription Failed. Check The Speech Runtime On The Computer", NULL);
        }
        goto cleanup;
    }

    if (text_buf.data) {
        trim_whitespace_inplace(text_buf.data);
        if (strcmp(engine, "whispercpp") == 0 && strcmp(text_buf.data, "[BLANK_AUDIO]") == 0) {
            text_buf.data[0] = '\0';
        }
    }
    if (!text_buf.data || text_buf.data[0] == '\0') {
        strbuf_free(&text_buf);
        set_json_error(resp, 422, "No Speech Detected", NULL);
        goto cleanup;
    }

    uint64_t duration_ms = monotonic_ms() - start_ms;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        strbuf_free(&text_buf);
        set_json_error(resp, 500, "Out Of Memory", NULL);
        goto cleanup;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "text", text_buf.data);
    yyjson_mut_obj_add_str(doc, root, "model", model);
    yyjson_mut_obj_add_int(doc, root, "durationMs", (int64_t)duration_ms);
    yyjson_mut_obj_add_int(doc, root, "audioBytes", audio_bytes);
    yyjson_mut_obj_add_int(doc, root, "uploadBytes", upload_bytes);

    size_t json_len = 0;
    char *json_str = yyjson_mut_to_str(doc, &json_len);
    yyjson_mut_doc_free(doc);
    strbuf_free(&text_buf);

    if (!json_str) {
        set_json_error(resp, 500, "Out Of Memory", NULL);
        goto cleanup;
    }
    resp->status = 200;
    snprintf(resp->content_type, sizeof(resp->content_type), "application/json");
    resp->extra_headers[0] = '\0';
    resp->body = (uint8_t *)json_str;
    resp->body_len = json_len;
    resp->owns_body = true;

cleanup:
    if (txt_path[0] != '\0') unlink(txt_path);
    if (wav_path[0] != '\0') unlink(wav_path);
    if (raw_path[0] != '\0') unlink(raw_path);
    pthread_mutex_lock(&sp->mu);
    sp->busy = false;
    pthread_mutex_unlock(&sp->mu);
}
