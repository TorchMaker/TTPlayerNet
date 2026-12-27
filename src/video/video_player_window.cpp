#include "ttplayer/video/video_backend.h"
#include "ttplayer/video/video_player_window.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <cwctype>

#include <nlohmann/json.hpp>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winhttp.lib")
#include <commctrl.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <oleauto.h>
#include <shlwapi.h>
#include <gdiplus.h>
#include <bcrypt.h>

#include "ttplayer/musicfree/musicfree_theme.h"
#include "ttplayer/musicfree/musicfree_frame.h"  // frame::Map / PaintBackground / ApplyWindowRegion
#include "ttplayer/musicfree/musicfree_http.h"   // DownloadText / DownloadBinary（HLS 拼接）
#include "ttplayer/musicfree/musicfree_types.h"  // NetworkConfig
#include "ttplayer/video/video_types.h"          // VideoParse（解析接口）
#include "ttplayer/video/video_history.h"        // 观看历史 / 续播进度
#include "ttplayer/video/video_resolve.h"        // ResolveVideoUrl（解析接口 + 播放页爬虫）
#include "ttplayer/video/video_player_js.h"      // IsBuiltinPlayerFlag（flag 派发）
#include "ttplayer/video/video_protocol_registry.h"  // 协议插件（HLS 本地代理等）
#include "ttplayer/video/video_web_host.h"       // 网页兜底宿主（exe 注入的工厂）
#include "ttplayer/musicfree/musicfree_http.h"
#include "ttplayer/skin/skin.h"                  // skin::BrowserSkin / DrawFrameButton
#include "ttplayer/skin/skin_frame.h"            // skin::DrawFrameBackground / CreateFrameRegion
#include "ttplayer/ui/dpi_scale.h"               // ui::ResolveScaleForWindow
#include "ttplayer/core/text.h"

#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "dwmapi.lib")

namespace ttplayer::video {

// 复用音乐窗的外框 / 按钮 / 字体主题（与音乐窗渲染管线同款）。
namespace theme = ttplayer::musicfree::theme;
// 复用音乐窗的 <browser_window> 皮肤坐标映射（九宫格 / 区域）。
namespace frame = ttplayer::musicfree::frame;

namespace {

// ----------------------------------------------------- Media Foundation 后端
// 每次 backend->Open 递增：重建会话（拖动进度条按起点重开代理）时，旧 engine
// 在 Shutdown 之后仍可能投递在途的 ERROR / ENDED / PAUSE 事件，会把新会话的
// playing / error_text 打回去、误显示「播放失败」并藏掉渲染子窗口。
std::atomic<unsigned> g_media_engine_serial{0};

// ★ 2026-12-10「卡顿 → 切源 → 从头开始」恢复策略：
//   同一条线路先原地按当前位置重开若干次，仍持续失败才允许自动换源。
//   （旧实现：预判前方无缓冲 5s 直接换源；后端错误只重试 1 次就换源。）
constexpr int kMaxErrorRetries = 3;        // 播放中后端错误：同源重建次数
constexpr int kMaxSameSourceReloads = 4;   // 单条线路累计原地重载上限
constexpr DWORD kRecoverCooldownMs = 8000; // 两次原地重载的最小间隔

class MediaEngineNotify : public IMFMediaEngineNotify {
public:
    explicit MediaEngineNotify(VideoBackendCallbacks cb, unsigned serial)
        : cb_(std::move(cb)), serial_(serial) {}
    ~MediaEngineNotify() = default;

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&ref_));
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return static_cast<ULONG>(r);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IMFMediaEngineNotify) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR param1,
                                          DWORD param2) override {
        (void)param1; (void)param2;
        if (serial_ != g_media_engine_serial.load(std::memory_order_acquire))
            return S_OK;  // 旧 engine 的迟到事件，一律丢弃
        switch (event) {
            case MF_MEDIA_ENGINE_EVENT_LOADEDDATA:
                if (cb_.on_ready) cb_.on_ready();
                break;
            case MF_MEDIA_ENGINE_EVENT_PLAY:
                if (cb_.on_playing) cb_.on_playing(true);
                break;
            case MF_MEDIA_ENGINE_EVENT_PAUSE:
                if (cb_.on_playing) cb_.on_playing(false);
                break;
            case MF_MEDIA_ENGINE_EVENT_ENDED:
                if (cb_.on_end) cb_.on_end();
                break;
            case MF_MEDIA_ENGINE_EVENT_ERROR:
                if (cb_.on_error) cb_.on_error("播放失败（解码或网络错误）");
                break;
            // 缓冲状态（HTML5 waiting/stalled/playing 的 MF 对应事件）：
            // 「卡住但没有任何提示」就是因为这些事件没接——现在用于
            // 「正在缓冲」浮层、冻结假进度、缓冲超时自动重试。
            case MF_MEDIA_ENGINE_EVENT_WAITING:
            case MF_MEDIA_ENGINE_EVENT_STALLED:
                if (cb_.on_buffering) cb_.on_buffering(true);
                break;
            case MF_MEDIA_ENGINE_EVENT_PLAYING:
                if (cb_.on_buffering) cb_.on_buffering(false);
                break;
            default:
                break;
        }
        return S_OK;
    }
private:
    VideoBackendCallbacks cb_;
    unsigned serial_ = 0;
    LONG ref_ = 1;
};

class MediaFoundationBackend : public IVideoBackend {
public:
    explicit MediaFoundationBackend(VideoBackendCallbacks cb) : cb_(std::move(cb)) {
        static std::once_flag once;
        std::call_once(once, [] {
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            MFStartup(MF_VERSION, MFSTARTUP_FULL);
        });
    }
    ~MediaFoundationBackend() override { Close(); }

    bool Open(HWND render_hwnd, const std::wstring& url,
              const std::map<std::string, std::string>& headers) override {
        (void)headers;  // 窗口化 MediaEngine 无法自定义请求头，直链即可
        // 必须在 Close() **之前**递增：Shutdown 期间同步投递的旧事件也要被过滤。
        const unsigned my_serial = g_media_engine_serial.fetch_add(
                                       1, std::memory_order_acq_rel) + 1;
        Close();
        if (!render_hwnd) return false;

        notify_ = new MediaEngineNotify(cb_, my_serial);
        if (FAILED(MFCreateAttributes(&attr_, 2))) { Close(); return false; }
        attr_->SetUnknown(MF_MEDIA_ENGINE_CALLBACK,
                          static_cast<IMFMediaEngineNotify*>(notify_));
        attr_->SetUINT64(MF_MEDIA_ENGINE_PLAYBACK_HWND,
                         static_cast<UINT64>(reinterpret_cast<UINT_PTR>(render_hwnd)));

        IMFMediaEngineClassFactory* factory = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr,
                                      CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&factory));
        if (FAILED(hr) || !factory) { Close(); return false; }
        hr = factory->CreateInstance(0, attr_, &engine_);
        factory->Release();
        if (FAILED(hr) || !engine_) { Close(); return false; }

        BSTR b = SysAllocString(url.c_str());
        hr = engine_->SetSource(b);
        SysFreeString(b);
        if (FAILED(hr)) { Close(); return false; }

        engine_->SetVolume(volume_);
        engine_->SetMuted(muted_ ? TRUE : FALSE);
        opened_ = true;
        return true;
    }

    void Play() override { if (engine_ && opened_) { engine_->Play(); playing_ = true; } }
    void Pause() override { if (engine_ && opened_) { engine_->Pause(); playing_ = false; } }
    bool IsPlaying() const override { return playing_; }

    double GetPosition() const override {
        if (!engine_ || !opened_) return 0.0;
        // GetCurrentTime 在首帧前也可能返回 NaN；统一在这里归一，避免调用方
        // 把 NaN 直接拿去算进度 / 格式化时间。
        const double t = engine_->GetCurrentTime();
        return std::isfinite(t) && t > 0.0 ? t : 0.0;
    }
    double GetDuration() const override {
        if (!engine_ || !opened_) return 0.0;
        // ⚠ IMFMediaEngine::GetDuration 在时长未知（HLS / 未加载完）时返回
        // **NaN**，直接透出会导致 `static_cast<int>(NaN)` = INT_MIN，
        // 时间显示成 "-14:-8"。这里只把有限的正当值透出，未知一律 0。
        const double d = engine_->GetDuration();
        return std::isfinite(d) && d > 0.0 ? d : 0.0;
    }
    void Seek(double seconds) override {
        if (engine_ && opened_) engine_->SetCurrentTime(seconds);
    }

    void SetVolume(double volume) override {
        volume_ = volume;
        if (engine_ && opened_) engine_->SetVolume(volume);
    }
    void SetMuted(bool muted) override {
        muted_ = muted;
        if (engine_ && opened_) engine_->SetMuted(muted ? TRUE : FALSE);
    }
    bool IsMuted() const override { return muted_; }

    // 全屏由窗口层负责几何变化，这里只记录状态供查询。
    void SetFullscreen(bool fullscreen) override { fullscreen_ = fullscreen; }
    bool IsFullscreen() const override { return fullscreen_; }

    // display aspect ratio 优先：PAL / anamorphic 片源的像素并非正方形，
    // 只按 GetNativeVideoSize 算会算出错误的比例（全屏看起来被拉伸）。
    bool GetVideoSize(int* width, int* height) const override {
        if (width) *width = 0;
        if (height) *height = 0;
        if (!engine_ || !opened_) return false;
        DWORD cx = 0, cy = 0;
        const bool have_native =
            SUCCEEDED(engine_->GetNativeVideoSize(&cx, &cy)) && cx && cy;
        DWORD ax = 0, ay = 0;
        const bool have_dar =
            SUCCEEDED(engine_->GetVideoAspectRatio(&ax, &ay)) && ax && ay;
        // 元数据未就绪时 MF 常回 S_OK + 1:1；若像素尺寸明确不是方形，
        // 别用这个假的 1:1，否则画面会被压成小方块。
        bool dar_usable = have_dar;
        if (have_dar && ax == 1 && ay == 1 && have_native) {
            const double native = static_cast<double>(cx) / cy;
            if (std::fabs(native - 1.0) > 0.05) dar_usable = false;
        }
        if (dar_usable) {
            if (width) *width = static_cast<int>(ax);
            if (height) *height = static_cast<int>(ay);
            return true;
        }
        if (have_native) {
            if (width) *width = static_cast<int>(cx);
            if (height) *height = static_cast<int>(cy);
            return true;
        }
        return false;
    }

    void Close() override {
        if (engine_) { engine_->Shutdown(); engine_->Release(); engine_ = nullptr; }
        if (attr_) { attr_->Release(); attr_ = nullptr; }
        if (notify_) { notify_->Release(); notify_ = nullptr; }
        opened_ = false; playing_ = false;
    }
private:
    VideoBackendCallbacks cb_;
    IMFAttributes* attr_ = nullptr;
    IMFMediaEngine* engine_ = nullptr;
    MediaEngineNotify* notify_ = nullptr;
    bool opened_ = false;
    bool playing_ = false;
    bool fullscreen_ = false;
    bool muted_ = false;
    double volume_ = 1.0;
};

} // namespace

std::unique_ptr<IVideoBackend> CreateDefaultVideoBackend(VideoBackendCallbacks cb) {
    return std::make_unique<MediaFoundationBackend>(std::move(cb));
}

// 网页兜底宿主工厂的注入点：WebView2 只链接在 exe 上，核心库（本文件）
// 只保存 exe 在 OleInitialize 之后注入的函数指针，不引用任何 WebView2 符号。
namespace {
VideoWebHostFactory g_web_host_factory = nullptr;
}

void SetVideoWebHostFactory(VideoWebHostFactory factory) {
    g_web_host_factory = factory;
}

VideoWebHostFactory GetVideoWebHostFactory() { return g_web_host_factory; }

std::unique_ptr<IVideoBackend> LoadVideoBackendPlugin(
    const std::filesystem::path& dll, VideoBackendCallbacks cb) {
    (void)dll; (void)cb;
    return nullptr;
}

// ----------------------------------------------------------- 视频播放窗口
// 影视仓风格深色播放器：自绘标题栏 + 控制栏，圆形播放键、可拖动进度条、
// 音量滑条，全屏时控件 3 秒无操作自动隐藏。

namespace {

constexpr COLORREF kVidBg = RGB(13, 15, 20);        // 视频区底色
constexpr COLORREF kVidBar = RGB(19, 22, 30);       // 标题栏 / 控制栏
constexpr COLORREF kVidBarLine = RGB(38, 46, 62);   // 栏分隔线
constexpr COLORREF kVidText = RGB(232, 238, 244);
constexpr COLORREF kVidDim = RGB(138, 150, 166);
constexpr COLORREF kVidTrack = RGB(48, 56, 72);     // 进度条轨道
constexpr COLORREF kVidBuffered = RGB(128, 150, 185); // 进度条已缓冲段（明显亮于轨道，用户要求可见）
constexpr COLORREF kVidAccent = RGB(38, 166, 205);  // 主色（与应用一致）
constexpr COLORREF kVidAccentHot = RGB(64, 190, 226);
constexpr COLORREF kVidHot = RGB(52, 62, 80);       // 控件悬停底
constexpr COLORREF kVidError = RGB(235, 100, 100);
// 缓冲段最小可见宽度：几十秒缓冲在长片上按比例不足 1px，至少画这么宽。
constexpr int kMinBufferedPx = 12;

constexpr int kTitleH = 38;
constexpr int kFooterH = 58;

HFONT PlayerTitleFont() {
    static HFONT f = theme::CreateUiFont(-15, 600);
    return f;
}
HFONT PlayerSmallFont() {
    static HFONT f = theme::CreateUiFont(-12, 400);
    return f;
}

// --------------------------------------------------------------- 状态与布局
struct HlsShared {
    std::atomic<bool> cancel{false};
    // 全部分段 #EXTINF 之和（秒）。IMFMediaEngine 在 HLS / 拼接 ts 上经常
    // 拿不到时长（GetDuration 返回 NaN），用它兜底进度条与时间显示。
    std::atomic<double> total_duration{0.0};
};

// ---- AES-128-CBC 解密（HLS AES-128 加密段用）------------------------------
// 视频源里大量 m3u8 带 #EXT-X-KEY:METHOD=AES-128 —— 分段是 AES-128-CBC
// 加密的 TS。不解密直接拼出来的文件 MF 无法解码（表现为「无法播放」）。
bool AesCbcDecrypt128(const std::vector<std::uint8_t>& key,
                      const std::uint8_t iv[16],
                      const std::vector<std::uint8_t>& in,
                      std::vector<std::uint8_t>& out) {
    if (key.size() != 16 || in.empty() || (in.size() % 16) != 0) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key_handle = nullptr;
    bool ok = false;
    do {
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
                &alg, BCRYPT_AES_ALGORITHM, nullptr, 0)))
            break;
        if (!BCRYPT_SUCCESS(BCryptSetProperty(
                alg, BCRYPT_CHAINING_MODE,
                reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
                sizeof(BCRYPT_CHAIN_MODE_CBC), 0)))
            break;
        if (!BCRYPT_SUCCESS(BCryptGenerateSymmetricKey(
                alg, &key_handle, nullptr, 0,
                const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()), 0)))
            break;
        std::vector<std::uint8_t> buffer(in.size() + 16);
        ULONG done = 0;
        std::vector<std::uint8_t> iv_copy(iv, iv + 16);
        if (!BCRYPT_SUCCESS(BCryptDecrypt(
                key_handle, const_cast<PUCHAR>(in.data()),
                static_cast<ULONG>(in.size()), nullptr,
                iv_copy.data(), 16, buffer.data(),
                static_cast<ULONG>(buffer.size()), &done, 0)))
            break;
        buffer.resize(done);
        // 去 PKCS7 padding（解密段末尾 1..16 个同值字节）。
        if (!buffer.empty()) {
            const std::uint8_t pad = buffer.back();
            if (pad >= 1 && pad <= 16 && pad <= buffer.size())
                buffer.resize(buffer.size() - pad);
        }
        out = std::move(buffer);
        ok = true;
    } while (false);
    if (key_handle) BCryptDestroyKey(key_handle);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

// 协议插件监控线程的取消标记：线程持 weak_ptr，PlayerState 销毁后自然退出。
struct ProtoCancel {
    std::atomic<bool> cancelled{false};
};

// 后台解析线程 → UI 线程（WM_USER+7）的解析结果。除了媒体直链，还要把
// 播放器 / 解析接口返回的请求头（Referer、鉴权…）并进 open_headers，否则
// HLS 主索引能下、切片和 #EXT-X-KEY 却 403 —— 这正是 TVBox 能播而我们
// 播不了的主因之一。调用方 new，WndProc 负责 delete。
struct ResolvedMedia {
    std::wstring url;
    std::map<std::string, std::string> headers;
};

void AppendUiLog(const std::string& text);
void AppendPlayFailLog(const std::string& text);

// ───────────────────── WebView2 hls.js 本地播放桥（根治 MF chunked 假 EOF/时钟） ─────────────────────
// 原理（与 TVBox Desktop 同构）：Chromium <video> + hls.js（MSE）直接播放远端 m3u8，
// 本地回环 HTTP 服务只做两件事：
//   1) 托管本地 HTML 页与 hls.min.js（同源 http://127.0.0.1:<port>/，无跨域问题）；
//   2) 作为透明上游中转拉 m3u8 / AES key / TS / fMP4 分片，在上游请求上正确附带
//      Referer / Origin / UA / 自定义头 / Range，并把 m3u8 内的分片、子列表、key、
//      init 段 URI 全部改写成本服务地址。
// 视频解码、缓冲、seek、码率自适应全由 hls.js 处理，不再产生无长度拼接 TS 流，
// 也从机制上消除了「假 EOF 触发播完」「GetCurrentTime 归零」「SetCurrentTime 无效」。
struct HlsWebServerState {
    std::atomic<bool> stop{false};
    SOCKET listener = INVALID_SOCKET;
    int port = 0;
    double start_sec = 0.0;
    std::string playlist_url;
    std::string ua;
    std::string referer;
    std::map<std::string, std::string> headers;
    std::string hls_js;             // 内存中的 hls.min.js（启动时一次读入）
    std::atomic<bool> drop_referer{false};
    std::atomic<bool> prefer_no_proxy{false};
};

std::string HlsUrlEncode(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

std::string HlsUrlDecode(const std::string& s) {
    auto hexv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int h = hexv(s[i + 1]), l = hexv(s[i + 2]);
            if (h >= 0 && l >= 0) {
                out.push_back(static_cast<char>((h << 4) | l));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string HlsWideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring HlsUtf8ToWide(const std::string& u) {
    if (u.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, u.c_str(), -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, u.c_str(), -1, out.data(), n);
    return out;
}

std::string HlsTrim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string HlsLower(const std::string& s) {
    std::string o = s;
    for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

std::string HlsNormalizePath(const std::string& path) {
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= path.size()) {
        const size_t slash = path.find('/', pos);
        const size_t end = slash == std::string::npos ? path.size() : slash;
        const std::string seg = path.substr(pos, end - pos);
        if (seg == "..") {
            if (!parts.empty() && parts.back() != "..") parts.pop_back();
            else parts.push_back("..");
        } else if (!seg.empty() && seg != ".") {
            parts.push_back(seg);
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    std::string out = "/";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += "/";
        out += parts[i];
    }
    if (!path.empty() && path.back() == '/' && out.size() > 1) out += "/";
    return out;
}

std::string HlsResolveUrl(const std::string& base, const std::string& rel_in) {
    std::string rel = HlsTrim(rel_in);
    if (rel.empty()) return base;
    const std::string low = HlsLower(rel);
    if (low.rfind("http://", 0) == 0 || low.rfind("https://", 0) == 0) return rel;
    if (rel.rfind("//", 0) == 0) {
        const size_t sc = base.find("://");
        const std::string scheme = sc == std::string::npos ? "https" : base.substr(0, sc);
        return scheme + ":" + rel;
    }
    const size_t scheme_pos = base.find("://");
    if (scheme_pos == std::string::npos) return rel;
    const size_t auth_start = scheme_pos + 3;
    const size_t slash_pos = base.find('/', auth_start);
    const std::string origin = slash_pos == std::string::npos
                                   ? base : base.substr(0, slash_pos);
    if (rel[0] == '/') {
        std::string p = rel, q;
        const size_t qpos = p.find_first_of("?#");
        if (qpos != std::string::npos) { q = p.substr(qpos); p = p.substr(0, qpos); }
        return origin + HlsNormalizePath(p) + q;
    }
    std::string bpath = slash_pos == std::string::npos ? "/" : base.substr(slash_pos);
    const size_t bq = bpath.find_first_of("?#");
    if (bq != std::string::npos) bpath = bpath.substr(0, bq);
    const size_t last_slash = bpath.find_last_of('/');
    const std::string dir = last_slash == std::string::npos ? "/" : bpath.substr(0, last_slash + 1);
    std::string full = dir + rel, q;
    const size_t qpos = full.find_first_of("?#");
    if (qpos != std::string::npos) { q = full.substr(qpos); full = full.substr(0, qpos); }
    return origin + HlsNormalizePath(full) + q;
}

std::wstring HlsEscapeWideUrl(const std::string& u8) {
    std::wstring w = HlsUtf8ToWide(u8.substr(0, u8.find('#')));
    static const char* kHex = "0123456789ABCDEF";
    const std::string raw = HlsWideToUtf8(w);
    std::string enc;
    enc.reserve(raw.size() + 16);
    for (unsigned char c : raw) {
        if (c >= 0x80 || c == ' ' || c == '"' || c == '<' || c == '>' || c == '`') {
            enc.push_back('%');
            enc.push_back(kHex[(c >> 4) & 0xF]);
            enc.push_back(kHex[c & 0xF]);
        } else {
            enc.push_back(static_cast<char>(c));
        }
    }
    return HlsUtf8ToWide(enc);
}

struct HlsFetchOut {
    DWORD status = 0;
    std::vector<std::uint8_t> body;
    std::string content_type;
    std::string content_range;
    std::string final_url;
    std::string err;                // 失败阶段（诊断日志用）
};

bool HlsHttpFetchOnce(const std::string& url, const std::string& ua,
                      const std::string& referer,
                      const std::map<std::string, std::string>& headers,
                      const std::string& range_header, bool no_proxy,
                      HlsFetchOut* out) {
    out->status = 0;
    out->body.clear();
    out->err.clear();
    std::string cur = url;
    for (int hop = 0; hop < 4; ++hop) {
        const std::wstring wurl = HlsEscapeWideUrl(cur);
        URL_COMPONENTSW uc{};
        uc.dwStructSize = sizeof(uc);
        uc.dwHostNameLength = 1;
        uc.dwUrlPathLength = 1;
        uc.dwExtraInfoLength = 1;
        if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) { out->err = "crack"; return false; }
        const bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
        const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
        std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
        if (uc.dwExtraInfoLength && uc.lpszExtraInfo)
            path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
        if (path.empty()) path = L"/";
        const size_t hf = path.find(L'#');
        if (hf != std::wstring::npos) path.resize(hf);

        const std::wstring ua_w = ua.empty()
            ? L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36"
            : HlsUtf8ToWide(ua);
        HINTERNET ses = WinHttpOpen(
            ua_w.c_str(),
            no_proxy ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses) { out->err = "winhttp_open"; return false; }
        WinHttpSetTimeouts(ses, 10000, 10000, 15000, 15000);
        HINTERNET con = WinHttpConnect(ses, host.c_str(),
                                       uc.nPort ? uc.nPort : (https ? 443 : 80), 0);
        if (!con) { WinHttpCloseHandle(ses); out->err = "connect"; return false; }
        HINTERNET req = WinHttpOpenRequest(con, L"GET", path.c_str(), nullptr,
                                           WINHTTP_NO_REFERER,
                                           WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           https ? WINHTTP_FLAG_SECURE : 0);
        bool ok = false;
        if (req) {
            if (https) {
                DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                              SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                              SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                              SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
                WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
            }
            DWORD pol = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
            WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &pol, sizeof(pol));
            std::wstring extra;
            if (!referer.empty())
                extra += L"Referer: " + HlsUtf8ToWide(referer) + L"\r\n";
            for (const auto& kv : headers) {
                std::string k = HlsLower(kv.first);
                if (kv.first.empty() || kv.second.empty()) continue;
                if (k == "user-agent" || k == "referer" || k == "range" ||
                    k == "host" || k == "connection" || k == "content-length" ||
                    k == "accept-encoding") continue;
                extra += HlsUtf8ToWide(kv.first) + L": " + HlsUtf8ToWide(kv.second) + L"\r\n";
            }
            if (!range_header.empty())
                extra += L"Range: " + HlsUtf8ToWide(range_header) + L"\r\n";
            if (!extra.empty())
                WinHttpAddRequestHeaders(req, extra.c_str(), static_cast<DWORD>(-1),
                                         WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
            if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(req, nullptr)) {
                DWORD status = 0, ssz = sizeof(status);
                WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX);
                out->status = status;
                wchar_t ctbuf[512]{};
                DWORD ctsz = sizeof(ctbuf);
                if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_TYPE,
                                        WINHTTP_HEADER_NAME_BY_INDEX, ctbuf, &ctsz,
                                        WINHTTP_NO_HEADER_INDEX) && ctsz > 2)
                    out->content_type = HlsWideToUtf8(std::wstring(ctbuf, (ctsz - 2) / sizeof(wchar_t)));
                if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                    wchar_t loc[4096]{};
                    DWORD lsz = sizeof(loc);
                    if (WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                            loc, &lsz, WINHTTP_NO_HEADER_INDEX) && lsz > 2) {
                        std::string next = HlsResolveUrl(cur, HlsWideToUtf8(std::wstring(loc, (lsz - 2) / sizeof(wchar_t))));
                        WinHttpCloseHandle(req);
                        WinHttpCloseHandle(con);
                        WinHttpCloseHandle(ses);
                        if (!next.empty() && next != cur) { cur = next; continue; }
                        out->err = "redirect";
                        return false;
                    }
                }
                // 从原始响应头里精确提取 Content-Range（供 fMP4 字节范围请求透传）。
                {
                    DWORD rawlen = 0;
                    WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                        WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &rawlen, WINHTTP_NO_HEADER_INDEX);
                    if (rawlen > 0 && rawlen < 65536) {
                        std::wstring raw(rawlen / sizeof(wchar_t) + 1, L'\0');
                        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                                WINHTTP_HEADER_NAME_BY_INDEX, raw.data(), &rawlen,
                                                WINHTTP_NO_HEADER_INDEX)) {
                            raw.resize(rawlen / sizeof(wchar_t));
                            size_t lp = 0;
                            while (lp < raw.size()) {
                                size_t le = raw.find(L'\n', lp);
                                if (le == std::wstring::npos) le = raw.size();
                                std::wstring line = raw.substr(lp, le - lp);
                                if (!line.empty() && line.back() == L'\r') line.pop_back();
                                std::wstring lline = line;
                                for (auto& ch : lline) ch = towlower(ch);
                                if (lline.rfind(L"content-range:", 0) == 0) {
                                    out->content_range = HlsTrim(HlsWideToUtf8(line.substr(14)));
                                    break;
                                }
                                lp = le + 1;
                            }
                        }
                    }
                }
                bool read_ok = true;
                for (;;) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(req, &avail)) { read_ok = false; break; }
                    if (avail == 0) break;
                    if (out->body.size() + avail > 64u * 1024u * 1024u) { read_ok = false; break; }
                    const size_t old = out->body.size();
                    out->body.resize(old + avail);
                    DWORD got = 0;
                    if (!WinHttpReadData(req, out->body.data() + old, avail, &got)) {
                        read_ok = false; break;
                    }
                    out->body.resize(old + got);
                    if (got == 0) break;
                }
                out->final_url = cur;
                ok = read_ok;
                if (!read_ok) out->err = "read";
            } else {
                out->err = "sendrecv";
            }
            WinHttpCloseHandle(req);
        } else {
            out->err = "openreq";
        }
        WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
        return ok;
    }
    out->err = "hops";
    return false;
}

bool HlsFetchUpstream(const std::string& url, const std::shared_ptr<HlsWebServerState>& st,
                      const std::string& range_header, HlsFetchOut* out) {
    std::string ref = st->drop_referer.load() ? "" : st->referer;
    if (ref.empty()) {
        const size_t sp = url.find("://");
        if (sp != std::string::npos) {
            const size_t sl = url.find('/', sp + 3);
            ref = url.substr(0, sl == std::string::npos ? url.size() : sl) + "/";
        }
    }
    const bool no_proxy = st->prefer_no_proxy.load();
    auto good = [](const HlsFetchOut& r) {
        return r.status >= 200 && r.status < 300;
    };
    // ★ 系统代理（如 Clash/FastGithub）对部分视频源会返回 403/407/502 而不是
    //   连接失败。旧逻辑只要「收到 HTTP 响应」就当成功返回，403 响应体被当成
    //   m3u8 判成 not m3u8 → 页面黑屏无法播放。这里只要非 2xx 就回退直连重试，
    //   直连成功则记住 prefer_no_proxy，后续分片请求直接走直连。
    HlsFetchOut first;
    const bool got = HlsHttpFetchOnce(url, st->ua, ref, st->headers,
                                      range_header, no_proxy, &first);
    if ((!got || !good(first)) && !no_proxy) {
        HlsFetchOut direct;
        if (HlsHttpFetchOnce(url, st->ua, ref, st->headers, range_header,
                             true, &direct) && good(direct)) {
            st->prefer_no_proxy.store(true);
            *out = std::move(direct);
            return true;
        }
    }
    if (!got) {
        *out = std::move(first);
        return false;
    }
    *out = std::move(first);
    if ((out->status == 403 || out->status == 401) && !ref.empty()) {
        HlsFetchOut r2;
        if (HlsHttpFetchOnce(url, st->ua, "", st->headers, range_header,
                             st->prefer_no_proxy.load(), &r2) &&
            good(r2)) {
            st->drop_referer.store(true);
            *out = std::move(r2);
        }
    }
    return true;
}

std::string HlsRewritePlaylist(const std::string& text, const std::string& base_url) {
    std::string out;
    out.reserve(text.size() + 4096);
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string ln = text.substr(pos, eol - pos);
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        pos = eol == text.size() ? eol : eol + 1;
        std::string t = HlsTrim(ln);
        if (t.empty()) { out += "\n"; continue; }
        if (t[0] == '#') {
            size_t up = ln.find("URI=\"");
            char quote = '"';
            if (up == std::string::npos) {
                up = ln.find("URI='");
                quote = '\'';
            }
            if (up != std::string::npos) {
                const size_t vs = up + 5;
                const size_t ve = ln.find(quote, vs);
                if (ve != std::string::npos) {
                    const std::string absu = HlsResolveUrl(base_url, ln.substr(vs, ve - vs));
                    ln = ln.substr(0, vs) + "/p?u=" + HlsUrlEncode(absu) + ln.substr(ve);
                }
            }
            out += ln + "\n";
        } else {
            const std::string absu = HlsResolveUrl(base_url, t);
            out += "/p?u=" + HlsUrlEncode(absu) + "\n";
        }
    }
    return out;
}

bool HlsSendAllSocket(SOCKET s, const void* data, size_t n) {
    if (!data || n == 0) return true;
    const char* p = static_cast<const char*>(data);
    size_t left = n;
    while (left > 0) {
        const int k = send(s, p, static_cast<int>(left > 65536 ? 65536 : left), 0);
        if (k <= 0) return false;
        p += k; left -= static_cast<size_t>(k);
    }
    return true;
}

void HlsSendResponse(SOCKET s, DWORD code, const char* reason, const std::string& ctype,
                     const void* data, size_t len, const std::string& extra = {}) {
    char head[768];
    const int hn = std::snprintf(
        head, sizeof(head),
        "HTTP/1.1 %lu %s\r\nContent-Type: %s\r\nContent-Length: %llu\r\n"
        "Access-Control-Allow-Origin: *\r\nCache-Control: no-store\r\n"
        "Connection: close\r\n%s\r\n",
        static_cast<unsigned long>(code), reason, ctype.c_str(),
        static_cast<unsigned long long>(len), extra.c_str());
    if (hn <= 0) return;
    if (!HlsSendAllSocket(s, head, static_cast<size_t>(hn))) return;
    if (len > 0 && data) HlsSendAllSocket(s, data, len);
}

const char* kHlsWebPage = R"TTPHTML(<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>TTPlayer HLS</title>
<style>html,body{margin:0;padding:0;width:100%;height:100%;background:#000;overflow:hidden;-webkit-user-select:none;user-select:none;cursor:default}video{width:100%;height:100%;object-fit:contain;background:#000}</style>
<script>
window.__ttpPost = function(s){
  try{ if(window.chrome && window.chrome.webview) window.chrome.webview.postMessage('TTPEV:'+s); }catch(e){}
};
window.onerror = function(m, src, line, col){
  window.__ttpPost('jserr:' + String(m) + '@' + String(line) + ':' + String(col));
  return false;
};
window.__ttpPost('boot');
</script>
<script src="/hls.min.js" onerror="window.__ttpPost('fatal:js-load')"></script>
</head><body>
<video id="v" autoplay playsinline></video>
<script>
(function(){
  function post(s){ window.__ttpPost(s); }
  var v = document.getElementById('v');
  var START = __START_SEC__;
  var playedOnce = false, manifestAt = 0, watchSent = 0, netErrs = 0, autoMuted = false;
  var startedAt = Date.now();
  v.addEventListener('playing', function(){
    playedOnce = true;
    if (autoMuted) { autoMuted = false; try { v.muted = false; } catch(e){} }
    post('playing');
  });
  v.addEventListener('pause', function(){ post('paused'); });
  v.addEventListener('waiting', function(){ post('waiting'); });
  v.addEventListener('error', function(){
    try { post('fatal:video:' + (v.error ? v.error.code : 0)); } catch(e){ post('fatal:video'); }
  });
  post('script:hls=' + (window.Hls ? '1' : '0'));
  if (!window.Hls || !Hls.isSupported()) { post('fatal:hls-unsupported'); return; }
  var hls = new Hls({
    maxBufferLength: 30,
    backBufferLength: 30,
    startPosition: (START > 0 ? START : -1),
    manifestLoadingTimeOut: 15000,
    manifestLoadingMaxRetry: 3,
    levelLoadingTimeOut: 15000,
    levelLoadingMaxRetry: 4,
    fragLoadingTimeOut: 20000,
    fragLoadingMaxRetry: 4,
    abrEwmaDefaultEstimate: 4e6
  });
  var recovered = 0, lastPlayMs = 0, bestPicked = false;
  function tryPlay(){
    try {
      var p = v.play();
      if (p && p.catch) p.catch(function(e){
        post('play-rejected:' + (e && e.name ? e.name : 'err'));
        // 自动播放策略拦截有声播放时，先静音起播，playing 后再取消静音。
        if (!autoMuted) {
          autoMuted = true;
          try { v.muted = true; } catch(e2){}
          try {
            var p2 = v.play();
            if (p2 && p2.catch) p2.catch(function(e3){ post('play-rejected2:' + (e3 && e3.name ? e3.name : 'err')); });
          } catch(e4) {}
        }
      });
    } catch(e) { post('play-throw'); }
  }
  hls.loadSource('/index.m3u8');
  hls.attachMedia(v);
  v.addEventListener('playing', function(){
    var now = Date.now();
    if (lastPlayMs && now - lastPlayMs > 15000) recovered = 0;
    lastPlayMs = now;
  });
  v.addEventListener('canplay', tryPlay);
  v.addEventListener('loadedmetadata', tryPlay);
  hls.on(Hls.Events.MANIFEST_PARSED, function(_, data){
    recovered = 0;
    manifestAt = Date.now();
    var lv = (data && data.levels) ? data.levels.length : 0;
    post('manifest levels=' + lv);
    if (!bestPicked && data && data.levels && data.levels.length >= 2) {
      bestPicked = true;
      var best = 0, bestScore = (data.levels[0].height || 0) * 1e6 + (data.levels[0].bitrate || 0);
      for (var i = 1; i < data.levels.length; i++) {
        var sc = (data.levels[i].height || 0) * 1e6 + (data.levels[i].bitrate || 0);
        if (sc > bestScore) { best = i; bestScore = sc; }
      }
      if (best > 0) hls.nextLevel = best;
    }
    tryPlay();
  });
  hls.on(Hls.Events.LEVEL_LOADED, function(_, data){
    if (data && data.details) post('level loaded frags=' + data.details.fragments.length);
  });
  hls.on(Hls.Events.ERROR, function(_, data){
    if (!data) return;
    if (!data.fatal) {
      if (netErrs < 3) { netErrs++; post('neterr:' + (data.type || '') + ':' + (data.details || '')); }
      return;
    }
    if (recovered < 2 && data.type === Hls.ErrorTypes.NETWORK_ERROR) {
      recovered++; hls.startLoad(); post('recover-network'); return;
    }
    if (recovered < 2 && data.type === Hls.ErrorTypes.MEDIA_ERROR) {
      recovered++; hls.recoverMediaError(); post('recover-media'); return;
    }
    post('fatal:' + (data.type || '') + ':' + (data.details || ''));
  });
  // 看门狗：20s 还没解析出 manifest，或解析后 15s 仍没开始播放 → 上报状态
  setInterval(function(){
    var now = Date.now();
    if (!manifestAt && now - startedAt > 25000 && watchSent === 0) {
      watchSent = 1;
      post('fatal:manifest-timeout');
      return;
    }
    if (manifestAt && !playedOnce && now - manifestAt > 15000 && watchSent === 0) {
      watchSent = 1;
      post('stalled:rs=' + v.readyState + ':net=' + v.networkState +
           ':ct=' + v.currentTime.toFixed(2) + ':buf=' + v.buffered.length +
           ':paused=' + (v.paused ? 1 : 0));
      tryPlay();
    }
  }, 1000);
})();
</script></body></html>)TTPHTML";

std::atomic<int> g_hls_web_req_seq{0};

std::string HlsShort(const std::string& s, size_t n) {
    std::string t = s;
    for (char& c : t)
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    return t.size() <= n ? t : t.substr(0, n) + "...";
}

void HlsWebServeClient(SOCKET c, std::shared_ptr<HlsWebServerState> st) {
    int tv = 15000;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    std::string req;
    char buf[4096];
    while (req.size() < 32768 && req.find("\r\n\r\n") == std::string::npos) {
        const int k = recv(c, buf, sizeof(buf), 0);
        if (k <= 0) { closesocket(c); return; }
        req.append(buf, static_cast<size_t>(k));
    }
    std::string method, target;
    {
        const size_t sp1 = req.find(' ');
        const size_t sp2 = sp1 == std::string::npos ? std::string::npos : req.find(' ', sp1 + 1);
        if (sp1 != std::string::npos && sp2 != std::string::npos) {
            method = req.substr(0, sp1);
            target = req.substr(sp1 + 1, sp2 - sp1 - 1);
        }
    }
    std::string range;
    for (size_t pos = 0; pos < req.size();) {
        size_t eol = req.find("\r\n", pos);
        if (eol == std::string::npos) break;
        std::string line = req.substr(pos, eol - pos);
        if (line.size() > 6 && HlsLower(line.substr(0, 6)) == "range:") {
            range = HlsTrim(line.substr(6));
            break;
        }
        pos = eol + 2;
    }
    const std::string path_only = target.substr(0, target.find('?'));
    const int req_seq = g_hls_web_req_seq.fetch_add(1, std::memory_order_relaxed);
    if (req_seq < 24)
        AppendUiLog("HLSWEB req #" + std::to_string(req_seq) + " " + method +
                    " " + HlsShort(path_only, 40) +
                    (range.empty() ? "" : " range=" + HlsShort(range, 32)));
    try {
        if (method != "GET" && method != "HEAD") {
            HlsSendResponse(c, 405, "Method Not Allowed", "text/plain", nullptr, 0);
        } else if (path_only == "/" || path_only == "/index.html") {
            std::string html = kHlsWebPage;
            char b[32];
            std::snprintf(b, sizeof(b), "%.3f", st->start_sec);
            const std::string stxt(b);
            const size_t at = html.find("__START_SEC__");
            if (at != std::string::npos)
                html.replace(at, sizeof("__START_SEC__") - 1, stxt);
            HlsSendResponse(c, 200, "OK", "text/html; charset=utf-8",
                            method == "HEAD" ? nullptr : html.data(),
                            method == "HEAD" ? 0 : html.size());
        } else if (path_only == "/hls.min.js") {
            HlsSendResponse(c, 200, "OK", "application/javascript; charset=utf-8",
                            method == "HEAD" ? nullptr : st->hls_js.data(),
                            method == "HEAD" ? 0 : st->hls_js.size());
        } else if (path_only == "/index.m3u8") {
            HlsFetchOut out;
            if (!HlsFetchUpstream(st->playlist_url, st, "", &out)) {
                AppendUiLog("HLSWEB index FAIL err=" + out.err + " status=" +
                            std::to_string(out.status) + " up=" +
                            HlsShort(st->playlist_url, 120));
                HlsSendResponse(c, 502, "Bad Gateway", "text/plain", "fetch failed", 11);
            } else {
                std::string body(out.body.begin(), out.body.end());
                const std::string head = body.substr(0, 256);
                if (head.find("#EXTM3U") == std::string::npos) {
                    AppendUiLog("HLSWEB index not-m3u8 status=" +
                                std::to_string(out.status) + " bytes=" +
                                std::to_string(body.size()) + " ct=" +
                                HlsShort(out.content_type, 40) + " head=" +
                                HlsShort(head, 90));
                    HlsSendResponse(c, 502, "Bad Gateway", "text/plain", "not m3u8", 8);
                } else {
                    const std::string rewritten = HlsRewritePlaylist(body, out.final_url.empty() ? st->playlist_url : out.final_url);
                    AppendUiLog("HLSWEB index ok status=" +
                                std::to_string(out.status) + " bytes=" +
                                std::to_string(body.size()) + " final=" +
                                HlsShort(out.final_url, 120) +
                                " no_proxy=" + (st->prefer_no_proxy.load() ? "1" : "0"));
                    HlsSendResponse(c, 200, "OK", "application/vnd.apple.mpegurl",
                                    rewritten.data(), rewritten.size());
                }
            }
        } else if (path_only == "/p") {
            std::string enc_u;
            const size_t q = target.find('?');
            if (q != std::string::npos) {
                std::string qs = target.substr(q + 1);
                size_t p = 0;
                while (p < qs.size()) {
                    size_t amp = qs.find('&', p);
                    if (amp == std::string::npos) amp = qs.size();
                    std::string kv = qs.substr(p, amp - p);
                    if (kv.rfind("u=", 0) == 0) { enc_u = kv.substr(2); break; }
                    p = amp + 1;
                }
            }
            const std::string upstream = HlsUrlDecode(enc_u);
            if (upstream.empty() || upstream.rfind("http", 0) != 0) {
                HlsSendResponse(c, 400, "Bad Request", "text/plain", "bad url", 7);
            } else {
                HlsFetchOut out;
                const bool got = HlsFetchUpstream(upstream, st, range, &out);
                if (!got || out.status < 200 || out.status >= 300) {
                    AppendUiLog("HLSWEB /p FAIL up=" + HlsShort(upstream, 110) +
                                " got=" + (got ? "1" : "0") + " status=" +
                                std::to_string(out.status) + " err=" + out.err);
                    const DWORD code = out.status ? out.status : 502;
                    HlsSendResponse(c, code, "Upstream Error", "text/plain", "upstream error", 13);
                } else {
                    const size_t head_n = out.body.size() < 256 ? out.body.size() : 256;
                    const std::string head(
                        reinterpret_cast<const char*>(out.body.data()), head_n);
                    std::string extra;
                    if (!out.content_range.empty())
                        extra = "Content-Range: " + out.content_range + "\r\n";
                    if (head.find("#EXTM3U") != std::string::npos) {
                        AppendUiLog("HLSWEB /p playlist up=" + HlsShort(upstream, 90) +
                                    " bytes=" + std::to_string(out.body.size()) +
                                    " final=" + HlsShort(out.final_url, 100));
                        std::string txt(out.body.begin(), out.body.end());
                        const std::string rw = HlsRewritePlaylist(
                            txt, out.final_url.empty() ? upstream : out.final_url);
                        HlsSendResponse(c, 200, "OK", "application/vnd.apple.mpegurl", rw.data(), rw.size());
                    } else {
                        if (req_seq < 16)
                            AppendUiLog("HLSWEB /p ok up=" + HlsShort(upstream, 80) +
                                        " status=" + std::to_string(out.status) +
                                        " bytes=" + std::to_string(out.body.size()) +
                                        " ct=" + HlsShort(out.content_type, 30));
                        std::string ct = out.content_type.empty() ? "application/octet-stream" : out.content_type;
                        const size_t sc = ct.find(';');
                        if (sc != std::string::npos) ct = ct.substr(0, sc);
                        HlsSendResponse(c, out.status, "OK", ct,
                                        out.body.data(), out.body.size(), extra);
                    }
                }
            }
        } else {
            HlsSendResponse(c, 404, "Not Found", "text/plain", "404", 3);
        }
    } catch (...) {
        HlsSendResponse(c, 500, "Internal Error", "text/plain", "err", 3);
    }
    shutdown(c, SD_SEND);
    closesocket(c);
}

class HlsWebServer {
public:
    HlsWebServer() = default;
    ~HlsWebServer() { Stop(); }
    HlsWebServer(const HlsWebServer&) = delete;
    HlsWebServer& operator=(const HlsWebServer&) = delete;

    bool Start(const std::wstring& playlist_url, const std::map<std::string, std::string>& headers,
               double start_sec, const std::filesystem::path& hls_js_path) {
        try {
            std::ifstream jf(hls_js_path, std::ios::binary);
            if (!jf) return false;
            std::string hlsjs((std::istreambuf_iterator<char>(jf)), std::istreambuf_iterator<char>());
            if (hlsjs.size() < 100000) return false;

            auto st = std::make_shared<HlsWebServerState>();
            st->hls_js = std::move(hlsjs);
            st->playlist_url = HlsWideToUtf8(playlist_url);
            st->start_sec = start_sec > 0.0 ? start_sec : 0.0;
            for (const auto& kv : headers) {
                const std::string k = HlsLower(kv.first);
                if (k == "user-agent") st->ua = kv.second;
                else if (k == "referer") st->referer = kv.second;
                else st->headers[kv.first] = kv.second;
            }
            WSADATA wsa{};
            if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
            st->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (st->listener == INVALID_SOCKET) return false;
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            if (bind(st->listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
                listen(st->listener, 64) != 0) {
                closesocket(st->listener);
                st->listener = INVALID_SOCKET;
                return false;
            }
            sockaddr_in b{}; int bl = sizeof(b);
            if (getsockname(st->listener, reinterpret_cast<sockaddr*>(&b), &bl) != 0) {
                closesocket(st->listener);
                st->listener = INVALID_SOCKET;
                return false;
            }
            st->port = ntohs(b.sin_port);
            state_ = st;
            auto weak = std::weak_ptr<HlsWebServerState>(st);
            accept_th_ = std::thread([weak]() {
                for (;;) {
                    auto s = weak.lock();
                    if (!s || s->stop.load()) return;
                    SOCKET listener_copy = s->listener;
                    SOCKET c = accept(listener_copy, nullptr, nullptr);
                    if (c == INVALID_SOCKET) {
                        if (s->stop.load()) return;
                        Sleep(20);
                        continue;
                    }
                    std::thread(HlsWebServeClient, c, s).detach();
                }
            });
            url_ = L"http://127.0.0.1:" + std::to_wstring(st->port) + L"/";
            return true;
        } catch (...) {
            Stop();
            return false;
        }
    }

    const std::wstring& Url() const { return url_; }

    void Stop() {
        if (state_) {
            state_->stop.store(true);
            if (state_->listener != INVALID_SOCKET) {
                shutdown(state_->listener, SD_BOTH);
                closesocket(state_->listener);
                state_->listener = INVALID_SOCKET;
            }
        }
        if (accept_th_.joinable()) accept_th_.join();
        state_.reset();
    }

private:
    std::shared_ptr<HlsWebServerState> state_;
    std::thread accept_th_;
    std::wstring url_;
};

struct PlayerState {
    HWND hwnd{};
    HWND video_host{};
    HWND owner{};
    std::unique_ptr<IVideoBackend> backend;
    RECT title{};        // 标题栏整条
    RECT title_rect{};   // 标题可绘制区（右侧留出按钮）
    RECT close_btn{};
    RECT fs_btn{};
    RECT content{};      // 视频画面区
    RECT footer{};       // 控制栏整条
    RECT play_btn{};     // 圆形播放 / 暂停
    RECT progress{};     // 进度条轨道
    RECT time_text{};
    RECT vol_btn{};
    RECT vol_slider{};
    bool playing = false;
    // ★ 用户主动暂停（点播放键 / 空格 / 点画面中间）。暂停期间**一律不做**
    //   卡住判定 / 缓冲超时恢复 / 前方分片预判 / 自动换源：用户不动就不是
    //   卡住，而且没有播放也无从判断后面会不会卡（用户 2026-11-27 反馈：
    //   「长时间暂停的时候会切源」）。真机日志：暂停 68s 后 MF 因为不再读流
    //   发出 WAITING → 10s 缓冲超时 → RECOVER 重建（还顺手把播放恢复了）→
    //   预判再换源，整条链都是误判。
    bool user_paused = false;
    bool got_ready = false;   // LOADEDDATA 已到（开始出画面）
    bool opened_ok = false;   // backend->Open 成功
    double volume = 1.0;      // 本地音量镜像（后端接口没有 getter）
    int hover_id = 0;
    int pressed_id = 0;
    // WebView2 页面回推的鼠标事件（mouse:down）投递出的 WM_LBUTTONDOWN：不调
    // SetCapture。WebView2 按着鼠标时自带隐式捕获，会继续把 mousemove/up 回推
    // 过来；父窗若抢走捕获，WebView2 会因丢失捕获补发 mouseup，同一次点击被
    // 处理两次（按钮连点两下）。这两个标记只服务于这条转发路径。
    bool web_mouse_down_pending = false;
    bool mouse_from_web = false;
    bool dragging_progress = false;
    double drag_pos = 0.0;    // 拖动中的预览位置（秒）
    double drag_ratio = 0.0;  // 拖动比例（时长未知时只用来画滑块）
    DWORD last_drag_seek = 0; // 拖动中 Seek 节流（120ms）
    bool dragging_volume = false;
    // 时长兜底：后端 GetDuration 返回 NaN/0 时用 HLS 分段 #EXTINF 之和。
    double duration_hint = 0.0;
    // 每次换集 / 换线自增：后台时长探测回来时比对，避免旧地址的时长盖到新集。
    unsigned open_serial = 0;
    // 本地代理不支持 Range（如 AES-128 HLS 走 chunked）→ 旧的 MF Seek 无效。
    // 只用于日志/诊断，不再用来阻止拖动（见 NeedsRestartSeek）。
    bool seek_unsupported = false;
    // ★ 长期「进度条拖不动」的根治（2026-11-10 第二轮，真机日志实证）：
    //   MF 对本地 HLS 代理的 chunked 流 GetCurrentTime 恒 0、SetCurrentTime
    //   完全无效（player_ui.log: SEEK target=706.2 mode=native 后画面不动）。
    //   Seek 改为「用 /s/<秒>/stream.ts 重开代理会话」，并在这里维护显示
    //   时间基准，否则重开后位置又从 0 开始、滑块依旧回弹。
    std::wstring protocol_media_url;   // 当前协议会话给出的 media URL
    double seek_offset = 0.0;          // 重开会话后画面起点（秒）
    double play_clock_base = 0.0;      // 显示时间轴位置（秒）
    DWORD play_clock_tick = 0;
    // 后端 GetCurrentTime 增量推进：MF 对 HLS 代理流会返回会话内秒数或原始
    // TS 绝对时间戳。只用「两次采样之间的合理增量」推进，卡顿时 raw 不动 →
    // 进度停住；绝对时间戳跳变时只重建基准，不把跳变量加进显示时间。
    double last_backend_pos = -1.0;    // -1 = 开场/跳转后尚未采样
    double last_backend_delta = 0.0;   // 诊断用：上一次采用的增量
    double last_raw_delta = 0.0;       // 诊断用：当前原始差值（可能被拒绝）
    int rejected_delta_count = 0;      // 诊断用：跳变/回退被拒绝次数
    DWORD data_gate_since = 0;         // 数据闸门开始冻结的时刻（0 = 未冻结）
    // ★ 绝对值锚定（2026-12-04 用户要求「矫正进度，保证位置准确」）：
    //   旧实现每拍 play_clock_base += delta，卡顿/跳变被拒绝的增量永久丢失，
    //   长时间播放会累积漂移。改为 pos = clock_at_origin + (raw - raw_origin)：
    //   raw 可信时严格跟随后端真实位置，无累加误差；raw 跳变时重建锚点、
    //   保持当前显示位置，不把跳变量灌进进度。
    double raw_origin = -1.0;          // 锚点：本会话首个可信 raw
    double clock_at_origin = 0.0;      // 锚点：对应时刻的显示位置
    // 广告插播检测：raw 大幅回退 = 广告片用了独立时间轴（真机 1688→15.2）。
    // 广告结束后 raw 大幅前进回正片时间轴，此时 MF 视频渲染器常卡在广告
    // 最后一帧（音频继续），需要重建一次让画面重新同步。
    DWORD ad_break_tick = 0;
    DWORD ad_resync_tick = 0;          // 上次广告重同步时刻（限频）
    bool backend_clock_usable = false; // 是否观察到过合理增量
    DWORD last_backend_progress_tick = 0;
    // 本地代理偶发断流：同源重试计数（不再只重开一次就换源）。
    // error_retried 仍保留为「本次错误周期已重试过」的闸门（数据闸门兜底用）。
    bool error_retried = false;
    int error_retry_count = 0;
    // 当前线路累计原地重载次数：只在真正换源/换集时清零，避免「重载成功
    // → READY 重置预算 → 再卡 → 无限重载但永不换源」。
    int source_reload_count = 0;
    DWORD last_recover_tick = 0;   // 上次原地重载时刻（防连续重建风暴）
    // 全屏自动隐藏控制条：WebView2 会吞掉 WM_MOUSEMOVE，不能只靠消息判断
    // 鼠标是否移动，定时器轮询屏幕光标坐标兜底。
    POINT last_cursor{};
    POINT hide_cursor{};       // 隐藏瞬间的光标位置：没真实位移就不唤出
    bool cursor_tracked = false;
    // 「智能全屏」：按视频显示宽高比把渲染子窗口等比居中，四周留黑边，
    // 绝不把画面拉伸铺满显示器。元数据晚到时由 WM_TIMER 轮询更新。
    int video_w = 0, video_h = 0;
    RECT video_rect{};
    // 双击画面的上一次点击时刻（GetMessageTime）。
    DWORD last_click_time = 0;
    std::wstring title_text = L"视频播放";
    std::wstring line_label;
    std::wstring error_text;
    // 网页兜底：官方网页线路（腾讯/优酷/B 站等）在所有解析接口都失败时，
    // 直接用 WebView2 在画面区加载该网页。web_host 由 exe 注入的工厂创建，
    // 核心库只持有纯接口指针；web_mode 为真时不再画「播放失败」浮层。
    std::unique_ptr<VideoWebHost> web_host;
    bool web_mode = false;
    bool hls_web_mode = false;          // HLS 走 WebView2+hls.js（MSE）而非本地拼接 TS 流
    std::shared_ptr<HlsWebServer> hls_web;
    DWORD last_hls_web_fatal = 0;
    // 「先隐藏嗅探、超时再显示」：网页线路兜底时先把 WebView2 挂在 0×0 区域，
    // 让页面脚本自己算出/请求到媒体直链（TTPMS 回推），命中就切原生播放；
    // 7 秒内没命中才把网页显示出来（用户仍能点页面播放器）。
    bool web_resolve_hidden = false;
    DWORD web_resolve_deadline = 0;
    // 网页播放形态下 <video> 的状态（脚本 250ms 回推）。自绘进度条/播放键
    // 与原生形态共用同一套状态读取与 Seek 路径。
    VideoWebState web_state{};
    bool web_muted = false;
    // 标题栏左侧的应用小图标（取主窗口图标）：自绘皮肤窗口没有系统标题栏，
    // 补上它才有「应用窗口」的左上角标识，与主窗 / 音乐窗连贯。
    HICON app_icon = nullptr;
    // 可切换线路（同一集的多源）。source_index 指向当前源；open_headers 是
    // 打开当前源时携带的请求头（切源时复用）。
    std::vector<VideoPlayerSource> sources;
    int source_index = 0;
    // 同集多线路自动兜底：首条线路失效（DNS/403/token 过期）时自动换下一条，
    // 计数到 sources.size()-1 为止，避免在死线路之间无限循环。
    int auto_source_tried = 0;
    // 同源重新解析：网页线路（WEB 插件）每次打开都会重新抓播放页换新令牌。
    // 401/402（hhplayer 这类单次令牌/限流）失败时先原样重开一次同一线路。
    int same_src_retry_index = -1;   // 已经重试过的线路下标
    bool resolve_retry_pending = false;
    std::map<std::string, std::string> open_headers;
    RECT source_btn{};        // 「切换源」按钮（标题栏，全屏药丸左侧）
    // 剧集切换：整部剧的选集列表（含每集自己的多线路）。电影为空 → 不显示
    // 「选集」按钮。切换时重开同一个播放窗（ShowVideoPlayer 的复用分支）。
    std::vector<VideoPlayerEpisode> episodes;
    RECT episode_btn{};       // 「选集」按钮（控制栏，切换源左侧）
    std::wstring base_title;  // 片名（不含「千千静听 · 」前缀，切集时复用）
    // ── 观看历史 / 续播 ───────────────────────────────────────────
    // history_id 由宿主（音乐窗桥 / 播放列表「视频」栏目）提供；非空时按
    // 3 秒节奏把「当前集 + 播放进度」写回 <exe>\video\history.json。
    std::wstring history_id;
    int current_ep = -1;        // 当前集在 episodes 里的下标（电影 -1）
    int pending_start_ms = 0;   // 首帧就绪后要跳到的位置（续播）
    // 卡住诊断（AdvancePlayClock 250ms 驱动）：显示位置连续 6s 不动记一条 STALL。
    double stall_last_pos = -1.0;
    int stall_ticks = 0;
    // 放大/缩小糊屏诊断：video_host 上一次显著缩放前的尺寸（面积变化 >40%
    // 才记，避免拖动窗口时刷屏）。
    int last_host_w = 0;
    int last_host_h = 0;
    // 缓冲状态（MF WAITING/STALLED 事件驱动）：true 时画「正在缓冲」浮层、
    // 冻结本地假进度；超过 10s 未恢复 → 自动重试。
    bool buffering = false;
    DWORD buffering_tick = 0;
    // 缓冲百分比（协议代理 poll_buffering 上报；-1=未知/不支持）。
    int buffer_percent = -1;
    // STALL 连续轮次：第 1 轮只记日志，第 2 轮（再卡 6s）触发自动恢复。
    int stall_rounds = 0;
    // 播放恢复预算：卡住/断流/解码错误共用。>0 时原地重开续播，
    // 耗尽后走既有 AUTO next source 自动换源。on_ready（出画面）重置。
    int recover_budget = 0;
    // 自动换源前记录的时长：新源时长首次可得时与它比对，差太多（>5% 且
    // >60s）说明不是同一内容，继续换下一条（用户要求「时间总长基本一致」）。
    double switch_expect_dur = 0.0;
    // 上述校验只对自动换源生效：手动菜单选线时置 true 跳过校验。
    bool switch_manual = false;
    // 多源速度对比（READY 后后台探测一次）：与 sources 同下标。
    // kbps = 该源首个分片的下载速度（-1=未测/失败）；dur = m3u8 的
    // EXTINF 总时长（0=未知，可换源前就做时长预检）。
    struct SourceSpeed {
        int kbps = -1;
        double dur = 0.0;
    };
    std::vector<SourceSpeed> source_speeds;
    bool speed_probe_started = false;
    // 窗口显著放大后重建渲染引擎的防抖（8s 内不重复重建）。
    DWORD last_rebuild_tick = 0;
    // 换源进度保持的基准位置：连续换源链（时长校验再换 / 中间源还没播出
    // 进度）中 CurrentPosition 会是 0，不能只靠即时值——第一次捕获到就
    // 存这里，后续换线沿用（换片/正常播完清零）。
    double resume_pos = 0.0;
    // 自动换线进行中（浮层显示「正在切换线路…」；on_ready 清除）。
    bool switching_hint = false;
    // 已投递但尚未执行的自动换源请求。恢复后必须撤销，避免「声音回来了
    // 还是被之前排队的换源切走」（用户 16:35 反馈）。
    std::string pending_switch_reason;
    DWORD pending_switch_tick = 0;
    // 后方分片健康预判：播放中代理「前方连续就绪数据」连续为 0 的 tick 数
    // （250ms/tick）。连续 3s = 后面的分片无法加载/非常缓慢 → 不等卡住就
    // 提前换源（旧源还在播，提前量即「无缝」）。
    int ahead_empty_ticks = 0;
    // 预判冷却：刚出画面（片头缓冲期）与刚 seek/重开后，前方就绪本来就少，
    // 不能触发预判（用户反馈「片头刚出现就被切走了」）。
    DWORD ready_tick = 0;
    DWORD last_seek_tick = 0;
    // 自动换源全局冷却：预判 / 恢复换源 / 时长校验换源 / 错误换源共用。
    // 各路径曾互相叠加链式触发（用户反馈「频繁切换源」），任何一次自动
    // 换源后 12s 内不再自动换（手动点选不受限）。
    DWORD last_switch_tick = 0;
    // 进度条缓冲段末端（秒）：当前位置 + 前方已就绪时长（pct/100×15s）。
    // 0 = 未知。进度条上以浅色段显示「已缓冲到哪」（用户需求）。
    double buffer_end_sec = 0.0;
    DWORD last_buffer_log_tick = 0;   // 缓冲段诊断日志节流
    // 全屏控制条 overlay 子窗口：Windows 绘制铁律是父窗永远画在子窗口之下，
    // 视频铺满后父窗画的控制条会被 video_host 盖住 → 控制条必须是更晚创建
    // 的兄弟子窗口（Z 序在上）才能浮在视频上（用户：「全屏下方有一条黑色的
    // 预留空间，进度条应该遮挡画面」）。
    HWND footer_overlay = nullptr;
    // 选集面板：剧集太多时不能再用下拉菜单（会超出屏幕）。用一个可滚动的
    // 子窗口面板覆盖在画面上，列表由系统 LISTBOX 提供滚动条。
    HWND episode_panel = nullptr;
    HWND episode_list = nullptr;
    bool episode_panel_open = false;
    int episode_panel_count = 0;   // 当前面板显示的集数（按当前线路过滤后）
    // overlay 首帧诊断：show 之后是否真的画出来（每轮 show 只记一次）。
    bool overlay_paint_logged = false;
    bool start_applied = false;
    DWORD last_history_save = 0;
    // 单击画面中间 = 暂停/继续（与双击全屏共存：先挂起，确认不是双击再执行）。
    bool pending_content_toggle = false;
    bool content_double_clicked = false;  // 刚发生了双击全屏，本次抬起不暂停
    // HLS（m3u8）拼接：Media Foundation 在 Win10 1803+ 已移除内置 HLS 源，
    // m3u8 直链无法直接播。后台线程把全部 ts 分段拼成本地 .ts 再交给 MF。
    std::atomic<int> hls_percent{0};     // 0..100
    std::atomic<bool> hls_cancel{false};
    std::shared_ptr<struct HlsShared> hls_shared;  // 后台线程的取消标记
    std::wstring hls_prepared;           // 拼接完成的本地 .ts 路径
    std::string hls_error;
    bool hls_running = false;
    // ---- MF 直连 m3u8 尝试 ----
    // 影视仓秒进的根本原因是「流式播放」：IJK/Exo 原生边下边播。我们没有
    // 流式解码器，但**本机的 Media Foundation 若带 HLS 源，IMFMediaEngine
    // 就能直接流式播 m3u8**（Windows Media Feature Pack）。所以先直连试一次，
    // 8 秒内出画面就用它（= 秒进）；不奏效再回退到「全量拼接本地 ts」。
    bool hls_direct = false;             // 正在直连尝试
    DWORD hls_direct_deadline = 0;       // 直连尝试的超时时刻（GetTickCount）
    // 带请求头下载（Referer/鉴权直链 MF 无法直接播）落盘期间为 true，
    // 用来显示「正在准备播放…」浮层并在缓冲线程跑完前保持整窗重绘。
    bool download_running = false;
    // 协议插件会话（video\protocols\*.dll，如 HLS 本地代理）。
    // proto_session 由 VideoProtocolRegistry 管理；proto_cancel 是监控线程
    // 的取消标记（weak_ptr 模式，避免线程引用已销毁的 PlayerState）。
    ProtocolSession* proto_session = nullptr;
    std::shared_ptr<struct ProtoCancel> proto_cancel;
    // 播放地址解析中（影视仓 parses / 播放页爬虫）→ 显示「正在解析播放地址…」。
    bool resolving = false;
    // 解析接口列表（影视仓 parses 段）。
    std::vector<VideoParse> parses;
    // TVBox 自定义播放器：订阅级 playerUrl / 站点 player（JS 地址或内联脚本），
    // 以及相对地址拼接基准。按线路 flag 派发，见 ResolveVideoUrl。
    std::string player_url;
    std::string player_base_url;
    // 自定义 flag 的播放串即使看起来像直链，也要先过一次播放器解析。
    // 解析结果回传会重开同一条线路，用「已试过 + 线路下标」防止无限重入。
    bool player_tried = false;
    int player_tried_index = -1;
    // 全屏（窗口几何在这里改，后端只记录）+ 控件自动隐藏。
    bool window_fullscreen = false;
    bool controls_hidden = false;
    // 线路选择菜单是模态的，弹出期间不要让 2 秒计时把控制条藏掉。
    bool source_menu_open = false;
    // 拖动锚点：WM_MOVING 每次按「起始窗口矩形 + 光标位移」重新算，
    // 不能在上一次已吸附的矩形上继续吸附（会黏住拖不远）。
    bool move_anchored = false;
    RECT move_start_rect{};
    POINT move_start_cursor{};
    DWORD last_input = 0;
    bool tracking_mouse = false;
    // 全屏静止时隐藏鼠标光标：ShowCursor 是全局计数器，用此状态位保护，
    // 只在「显示/隐藏」翻转时调用一次，避免多次进入/退出全屏后计数失衡。
    bool cursor_visible = true;
    LONG_PTR saved_style = 0;
    RECT saved_rect{};
    // 皮肤（音乐窗 <browser_window> 段）：非空时外框走皮肤，否则自绘深色边框。
    const skin::BrowserSkin* browser_skin = nullptr;
    frame::Metrics skin_layout{};
    COLORREF skin_transparent = CLR_INVALID;
    bool skinned = false;
};

PlayerState* g_player = nullptr;

// 切换全屏（定义在窗口过程之后，这里先声明供过程内调用）。
void ToggleFullscreen(PlayerState* st);

// 全屏 + 静止超时才隐藏控制条（参考其他播放器）。
// 旧实现的坑：隐藏期间 HitTestId 返回 0，而 WebView2 会吞掉 WM_MOUSEMOVE，
// 导致「鼠标移动唤不出控件」→ 全屏后进度条永远点不中。现在由 WM_TIMER
// 轮询 GetCursorPos 兜底唤出，且 WM_LBUTTONDOWN 会先 TouchInput 再命中。
bool ControlsHidden(const PlayerState* st) {
    // 用户口中的「最大化」常指 Windows 窗口最大化而不是真全屏；旧判定只看
    // window_fullscreen，最大化时控制条永不隐藏（真机反馈）。两者都算沉浸态。
    return st && st->controls_hidden &&
           (st->window_fullscreen || (st->hwnd && IsZoomed(st->hwnd)));
}

// 全屏 / 窗口最大化都算沉浸态，静止超时后隐藏控制条。
bool ImmersiveWindow(PlayerState* st, HWND hwnd) {
    return st && (st->window_fullscreen || IsZoomed(hwnd));
}

// 控制栏唯一布局入口：从右往左排列 全屏 / 音量滑条 / 音量按钮 / 时间 / 进度，
// 最后统一 clamp 到客户区内。以前全屏按钮直接按 content.right-84 算，窗口被
// 拉伸/皮肤内容区越界时会跑到客户区外被裁掉（用户看到的「右下角只有音量滑条」）；
// 且控制栏底色是后画的（旧 WM_PAINT 先画按钮再填栏底），按钮实际被底色盖掉。
void LayoutFooterControls(PlayerState* st) {
    RECT cc{};
    GetClientRect(st->hwnd, &cc);
    const int cy = (st->footer.top + st->footer.bottom) / 2;
    const int left = std::max<int>(st->footer.left, cc.left);
    st->play_btn = {left + 14, cy - 19, left + 52, cy + 19};
    int right = std::min<int>(st->footer.right, cc.right) - 16;
    if (right < st->play_btn.right + 60) right = st->play_btn.right + 60;
    // 全屏按钮固定贴控制栏最右（用户要求：不放右上角，放下方）。
    st->fs_btn = {right - 40, cy - 15, right, cy + 15};
    // ★ 用户要求「切换源要在下方，并且可以选择不同名字的源」：按钮从标题栏
    //   移到控制栏、紧挨全屏键左侧，点击弹出所有线路名供直接选择（不再只是
    //   循环切下一个）。多线路时才占位。
    // 从右往左：全屏(40) 12 [切换源(78) 12] 音量滑条(70) 10 音量按钮(46)
    //           10 时间(104) 12 进度。
    int x = st->fs_btn.left - 12;
    if (st->sources.size() > 1) {
        st->source_btn = {x - 78, cy - 15, x, cy + 15};
        x = st->source_btn.left - 12;
    } else {
        st->source_btn = {};
    }
    // 「选集」按钮：剧集（episodes > 1）时放在切换源左侧，点开列出全部集数。
    if (st->episodes.size() > 1) {
        st->episode_btn = {x - 62, cy - 15, x, cy + 15};
        x = st->episode_btn.left - 12;
    } else {
        st->episode_btn = {};
    }
    st->vol_slider = {x - 70, cy - 3, x, cy + 3};
    x = st->vol_slider.left - 10;
    st->vol_btn = {x - 46, cy - 15, x, cy + 15};
    x = st->vol_btn.left - 10;
    st->time_text = {x - 104, cy - 15, x, cy + 15};
    int progress_left = st->play_btn.right + 12;
    int progress_right = st->time_text.left - 12;
    if (progress_right - progress_left < 80) {
        // 窄窗：先牺牲时间与音量按钮，再牺牲音量滑条，全屏按钮必须留下。
        st->time_text = {};
        st->vol_btn = {};
        st->source_btn = {};   // 窄窗：优先保进度条与全屏键
        st->episode_btn = {};
        st->vol_slider = {st->fs_btn.left - 12 - 70, cy - 3,
                          st->fs_btn.left - 12, cy + 3};
        progress_right = st->vol_slider.left - 12;
        if (progress_right - progress_left < 40) {
            st->vol_slider = {};
            progress_right = st->fs_btn.left - 12;
        }
        if (progress_right - progress_left < 20) {
            progress_right = progress_left;
        }
    }
    st->progress = {progress_left, cy - 3, progress_right, cy + 3};
    // 最终 clamp：所有矩形都不许越出客户区（多显示器/皮肤内容区越界时也成立）。
    auto clamp_rect = [&cc](RECT& r) {
        if (r.right <= r.left || r.bottom <= r.top) return;
        if (r.right > cc.right) {
            r.left -= r.right - cc.right;
            r.right = cc.right;
        }
        if (r.left < cc.left) {
            r.right += cc.left - r.left;
            r.left = cc.left;
        }
        if (r.right > cc.right) r.right = cc.right;
        if (r.bottom > cc.bottom) {
            r.top -= r.bottom - cc.bottom;
            r.bottom = cc.bottom;
        }
        if (r.top < cc.top) {
            r.bottom += cc.top - r.top;
            r.top = cc.top;
        }
        if (r.bottom > cc.bottom) r.bottom = cc.bottom;
    };
    clamp_rect(st->fs_btn);
    clamp_rect(st->source_btn);
    clamp_rect(st->episode_btn);
    clamp_rect(st->vol_slider);
    clamp_rect(st->vol_btn);
    clamp_rect(st->time_text);
    clamp_rect(st->progress);
}

// 按显示宽高比把矩形等比居中（letterbox）：取能完整放进 box 的最大缩放，
// 不裁剪、不拉伸；比例未知时原样返回 box。
RECT FitVideoRect(const RECT& box, int vw, int vh) {
    if (vw <= 0 || vh <= 0) return box;
    const double bw = static_cast<double>(box.right - box.left);
    const double bh = static_cast<double>(box.bottom - box.top);
    if (bw <= 0.0 || bh <= 0.0) return box;
    const double scale = std::min(bw / vw, bh / vh);
    const int fw = std::max(1, static_cast<int>(vw * scale));
    const int fh = std::max(1, static_cast<int>(vh * scale));
    const int x = box.left + static_cast<int>((bw - fw) / 2.0);
    const int y = box.top + static_cast<int>((bh - fh) / 2.0);
    return RECT{x, y, x + fw, y + fh};
}

// 定义在本文件后部（804 行附近，同一匿名 namespace）；LayoutPlayer 里的
// 糊屏诊断日志先于定义，需要前置声明。
void AppendUiLog(const std::string& text);
// 显著放大重建渲染引擎（定义在 RestartProxyAt 之后，同一匿名 namespace）。
bool RebuildRendererAt(PlayerState* st, double pos, int old_w, int old_h,
                       int new_w, int new_h, bool force);
// 布局联动：全屏且控制条可见 → overlay 铺在 footer 位置（盖在视频上）；
// 否则隐藏（非全屏由父窗画，隐藏控制条时视频全铺满）。
// 定义必须在 LayoutPlayer 之前（同匿名 namespace，调用点可见）。
void UpdateFooterOverlay(PlayerState* st) {
    if (!st || !st->footer_overlay) return;
    const bool show = st->window_fullscreen && !ControlsHidden(st) &&
                      st->footer.bottom > st->footer.top;
    const bool was_visible =
        (GetWindowLongPtrW(st->footer_overlay, GWL_STYLE) & WS_VISIBLE) != 0;
    if (show) {
        MoveWindow(st->footer_overlay, st->footer.left, st->footer.top,
                   st->footer.right - st->footer.left,
                   st->footer.bottom - st->footer.top, TRUE);
        // 每次显示都置顶：web_host（WebView2）等子窗口是**懒创建**的，晚于
        // overlay 创建会压在其上（父窗绘制永远在子窗之下 → 全屏控制条被盖住
        // = 用户反馈「全屏看不到进度条/播放按钮」）。置顶保证 overlay 永远
        // 浮在所有兄弟之上；仅调 Z 序，不移动/不激活。
        SetWindowPos(st->footer_overlay, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        if (was_visible)
            InvalidateRect(st->footer_overlay, nullptr, FALSE);
        else {
            ShowWindow(st->footer_overlay, SW_SHOW);
            st->overlay_paint_logged = false;
            RECT wr{};
            GetWindowRect(st->footer_overlay, &wr);
            char t[200];
            std::snprintf(t, sizeof(t),
                          "OVERLAY show rect=(%ld,%ld,%ld,%ld) style=0x%08llX",
                          wr.left, wr.top, wr.right, wr.bottom,
                          static_cast<unsigned long long>(
                              GetWindowLongPtrW(st->footer_overlay, GWL_STYLE)));
            AppendUiLog(t);
            // 诊断：控制条正中这一点上，最上层到底是哪个窗口。若返回的不是
            // overlay（而是 STATIC / MF 渲染子窗），说明它被视频盖住了。
            POINT probe{wr.left + (wr.right - wr.left) / 2,
                        wr.top + (wr.bottom - wr.top) / 2};
            const HWND top = WindowFromPoint(probe);
            wchar_t cls[64]{};
            if (top) GetClassNameW(top, cls, 64);
            char t2[260];
            std::snprintf(t2, sizeof(t2),
                          "OVERLAY zprobe top=%p same=%d class=%ls",
                          static_cast<void*>(top),
                          top == st->footer_overlay ? 1 : 0, cls);
            AppendUiLog(t2);
        }
    } else if (was_visible) {
        ShowWindow(st->footer_overlay, SW_HIDE);
        AppendUiLog("OVERLAY hide");
    }
}

// 当前显示位置（定义在本文件后部，同一匿名 namespace）。
double CurrentPosition(const PlayerState* st);

// 选集面板跟随窗口尺寸重新布局（定义必须早于 LayoutPlayer 的调用点）。
void UpdateEpisodePanelLayout(PlayerState* st) {
    if (!st || !st->episode_panel ||
        !IsWindowVisible(st->episode_panel)) return;
    RECT c{};
    GetClientRect(st->hwnd, &c);
    const int cw = static_cast<int>(c.right - c.left);
    const int ch = static_cast<int>(c.bottom - c.top);
    int w = std::min(cw - 80, 560);
    int h = std::min(ch - 120, 620);
    w = std::max(w, std::min(cw - 20, 320));
    h = std::max(h, std::min(ch - 40, 220));
    w = std::min(w, std::max(200, cw - 20));
    h = std::min(h, std::max(160, ch - 40));
    const int x = c.left + std::max(0, (cw - w) / 2);
    const int y = c.top + std::max(0, (ch - h) / 2);
    MoveWindow(st->episode_panel, x, y, w, h, TRUE);
}

void LayoutPlayer(PlayerState* st) {
    if (!st->hwnd) return;
    RECT c{};
    GetClientRect(st->hwnd, &c);
    const int w = c.right, h = c.bottom;
    const bool hide = ControlsHidden(st);
    const bool fs = st->window_fullscreen;
    // ★ 需求变更：web 模式下**不再收掉**自绘控制条。站点自带的进度条/播放框
    //   由 video_web_host.cpp 注入脚本隐藏；WebView2 只当渲染面，控制一律走
    //   自绘控制条（用户：「不要使用 web 视频的进度条和播放框，使用自定义的」）。
    // ★ 全屏：不再走皮肤坐标系，也不画皮肤位图（否则四周仍有皮肤边框）。
    // ★ 控制条隐藏时**绝不改变几何**：旧实现 hide 时把 footer 清空、content
    //   铺到 h，于是每轮 hide/show 都会 MoveWindow(video_host) 把画面缩放一次
    //   —— 既是肉眼可见的「隔几秒闪一下」，又会触发伪 WM_MOUSEMOVE 把刚隐藏
    //   的控制条立刻唤回。现在 footer/content 恒定，控制条只作为叠加层
    //   「画或不画」，画面矩形永远不动。
    if (fs) {
        st->skin_layout = {};
        st->title = {0, 0, w, 0};                 // 全屏无标题栏
        st->footer = RECT{0, h - kFooterH, w, h};
        // ★ 全屏画面铺满整个窗口（含控制条区域）：控制条由 footer overlay
        //   子窗口浮在视频上（父窗绘制永远在子窗口之下，预留空间就是用户
        //   抱怨的「下方一条黑条」）。
        st->content = RECT{0, 0, w, h};
        st->close_btn = {};
        st->title_rect = {};
        // source_btn 不再属于标题栏：统一由下面的 LayoutFooterControls 布局。
    } else if (st->skinned) {
        st->skin_layout = frame::Map(c, *st->browser_skin,
                                     ui::ResolveScaleForWindow(st->hwnd));
        const int title_h = st->skin_layout.content.top;
        const int cb = st->skin_layout.content.bottom;
        st->title = {0, 0, w, title_h};
        st->footer = RECT{st->skin_layout.content.left, cb - kFooterH,
                          st->skin_layout.content.right, cb};
        st->content = RECT{st->skin_layout.content.left,
                           st->skin_layout.content.top,
                           st->skin_layout.content.right, st->footer.top};
        st->close_btn = st->skin_layout.close;
        st->title_rect = {30, 0, st->close_btn.left - 12, title_h};
    } else {
        st->title = {0, 0, w, kTitleH};
        st->footer = RECT{0, h - kFooterH, w, h};
        st->content = RECT{0, st->title.bottom, w, st->footer.top};
        st->close_btn = {w - 42, 5, w - 12, 33};
        st->title_rect = {30, 0, st->close_btn.left - 12, kTitleH};
    }
    // ★ 智能全屏：渲染子窗口只占等比矩形，四周由父窗填纯黑。
    //   旧实现把 video_host 直接铺满 content，视频比例与显示器不一致时
    //   画面被拉伸（用户 2026-11-10 反馈「全屏好像拉伸了」）。
    st->video_rect = FitVideoRect(st->content, st->video_w, st->video_h);
    if (st->video_host) {
        const int hw = st->video_rect.right - st->video_rect.left;
        const int hh = st->video_rect.bottom - st->video_rect.top;
        // 糊屏诊断：呈现窗口显著放大/缩小时记一条（面积变化 >40%），
        // 与 READY 的 video_native 对照即可判定「分辨率没跟上窗口」还是
        // 「线路本身低清」。
        if (st->last_host_w > 0 && st->last_host_h > 0) {
            const double before = static_cast<double>(st->last_host_w) *
                                  st->last_host_h;
            const double after = static_cast<double>(hw) * hh;
            if (before > 0.0 && (after / before > 1.4 || after / before < 0.71)) {
                AppendUiLog("LAYOUT host " +
                            std::to_string(st->last_host_w) + "x" +
                            std::to_string(st->last_host_h) + " -> " +
                            std::to_string(hw) + "x" + std::to_string(hh) +
                            " video=" + std::to_string(st->video_w) + "x" +
                            std::to_string(st->video_h));
                // ★ 糊屏根治：显著**放大**后重建渲染引擎并续播——用户反复
                //   验证「小窗口放大糊、大窗口重开（切源）清晰」，重建即清晰。
                //   只在放大方向触发（缩小不糊），内部 8s 防抖。
                if (after / before > 1.4) {
                    RebuildRendererAt(st, CurrentPosition(st),
                                      st->last_host_w, st->last_host_h, hw,
                                      hh, /*force=*/false);
                }
                st->last_host_w = hw;
                st->last_host_h = hh;
            }
        } else {
            st->last_host_w = hw;
            st->last_host_h = hh;
        }
        MoveWindow(st->video_host, st->video_rect.left, st->video_rect.top,
                   hw, hh, TRUE);
    }
    // WebView2 子窗口只占画面区：底部控制栏留给父窗接收鼠标（否则 WebView2
    // 会把 WM_LBUTTONDOWN/MOUSEMOVE/LBUTTONUP 全吞掉，自绘进度条收不到点击）。
    if (st->web_host) st->web_host->Resize(st->content);
    if (hide || st->footer.bottom <= st->footer.top) {
        st->play_btn = {};
        st->fs_btn = {};
        st->source_btn = {};
        st->vol_btn = {};
        st->vol_slider = {};
        st->time_text = {};
        st->progress = {};
    } else {
        LayoutFooterControls(st);
    }
    // 全屏控制条 overlay 跟随几何/显隐（盖在视频上；非全屏隐藏由父窗画）。
    UpdateFooterOverlay(st);
    // 选集面板打开时跟随窗口尺寸重新居中，避免缩放/全屏后越界。
    UpdateEpisodePanelLayout(st);
}

// 无法播放的视频源信息日志：<exe>\video\play_fail.log（UTF-8 追加）。
// 用户遇到播不了的线路时不必反复点程序：这里记录影片/集名、线路名、
// 全部线路 URL、parses 数量与失败原因，直接看日志即可定位。
void AppendPlayFailLog(const std::string& text) {
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    std::wstring dir(exe);
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    const std::wstring path = dir.substr(0, slash) + L"\\video\\play_fail.log";
    // 简单轮转，避免日志无限增长。
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) &&
        fa.nFileSizeHigh == 0 && fa.nFileSizeLow > 512 * 1024)
        MoveFileExW(path.c_str(), (path + L".1").c_str(),
                    MOVEFILE_REPLACE_EXISTING);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"ab") != 0 || !f) return;
    char stamp[64]{};
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &now);
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
    std::fprintf(f, "\n==== %s ====\n%s\n", stamp, text.c_str());
    std::fclose(f);
}

// 日志里的 URL 去掉查询串（sign / token 等一次性凭据不落盘）。
std::string RedactUrl(std::string url) {
    const size_t q = url.find('?');
    if (q != std::string::npos) url = url.substr(0, q) + "?…";
    return url;
}

// 播放窗 UI 诊断日志：<exe>\video\player_ui.log（UTF-8，512KB 轮转）。
// 覆盖进度条命中/拖动/Seek、全屏切换、web 模式与协议链，便于无 GUI 定位。
void AppendUiLog(const std::string& text) {
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    std::wstring dir(exe);
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    const std::wstring path = dir.substr(0, slash) + L"\\video\\player_ui.log";
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(path).parent_path(), ec);
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) &&
        fa.nFileSizeHigh == 0 && fa.nFileSizeLow > 512 * 1024)
        MoveFileExW(path.c_str(), (path + L".1").c_str(),
                    MOVEFILE_REPLACE_EXISTING);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"ab") != 0 || !f) return;
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &now);
    char stamp[32]{};
    std::strftime(stamp, sizeof(stamp), "%m-%d %H:%M:%S", &tm);
    std::fprintf(f, "[%s] %s\n", stamp, text.c_str());
    std::fclose(f);
}

// ───────────── 播放窗位置/大小持久化：<exe>\video\player_window.json ─────────────
// 以前每次都用 CW_USEDEFAULT 创建，播放窗总是从系统默认位置（左上角附近）出现。
// 这里独立存一份，不动主程序配置（视频模块属于 ttplayer_video.dll）。
std::wstring VideoWindowStatePath() {
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return {};
    std::wstring dir(exe);
    const size_t slash = dir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    return dir.substr(0, slash) + L"\\video\\player_window.json";
}

// rect 是否属于「全屏态」矩形（±2px 容差）。两种命中：
//   1) 位置与某个显示器 rcMonitor 重合（标准全屏）；
//   2) **尺寸**与某个显示器一致——实测污染文件是 1920x1080@(74,-1080)，
//      与 rcMonitor(10,-1080) 原点差 64px（DWM/多屏排列偏移），只比位置
//      会漏掉，窗口照样开成整屏大小拖不动（用户反馈「打开就是窗口化全屏」）。
// 必须定义在 LoadVideoWindowPlacement 之前（加载时要用它拒绝已污染的文件）。
bool IsMonitorFullscreenRect(const RECT& r) {
    const int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return false;
    HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONULL);
    if (!mon)
        mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (!mon) return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfo(mon, &mi)) return false;
    const RECT& m = mi.rcMonitor;
    const bool same_pos = std::abs(r.left - m.left) <= 2 &&
                          std::abs(r.top - m.top) <= 2 &&
                          std::abs(r.right - m.right) <= 2 &&
                          std::abs(r.bottom - m.bottom) <= 2;
    const bool same_size = std::abs(w - (m.right - m.left)) <= 2 &&
                           std::abs(h - (m.bottom - m.top)) <= 2;
    return same_pos || same_size;
}

// 读取上次的还原态矩形与「是否最大化」。文件缺失/损坏一律返回 false。
bool LoadVideoWindowPlacement(RECT* out, bool* maximized) {
    if (out) *out = RECT{};
    if (maximized) *maximized = false;
    const std::wstring path = VideoWindowStatePath();
    if (path.empty()) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    nlohmann::json j;
    try {
        in >> j;
    } catch (...) {
        return false;   // 损坏的文件直接当没有，下次会重写
    }
    if (!j.is_object()) return false;
    RECT r{};
    r.left = j.value("left", 0);
    r.top = j.value("top", 0);
    const int w = j.value("width", 0);
    const int h = j.value("height", 0);
    if (w <= 0 || h <= 0) return false;
    r.right = r.left + w;
    r.bottom = r.top + h;
    if (maximized) *maximized = false;
    // ★ 不再恢复「最大化」：无边框 WS_POPUP 窗的最大化 = 铺满工作区的
    //   窗口化全屏（没边框、拖不动），正是用户反馈的「打开即假全屏」。
    //   历史文件里的 maximized:true 一律忽略，按普通窗口打开。
    // 已污染的文件（曾把全屏矩形存进来）：当损坏处理，回退默认尺寸——
    // 否则启动就是「假全屏、拖不了边框」（用户反馈）。
    if (IsMonitorFullscreenRect(r)) return false;
    if (out) *out = r;
    return true;
}

void SaveVideoWindowPlacement(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    WINDOWPLACEMENT wp{};
    wp.length = sizeof(wp);
    if (!GetWindowPlacement(hwnd, &wp)) return;
    // rcNormalPosition 是「还原态」矩形：最大化/最小化时也保存它，下次先还原
    // 到该位置再按需最大化。
    const RECT r = wp.rcNormalPosition;
    if (r.right <= r.left || r.bottom <= r.top) return;
    // ★ 全屏状态绝不保存：全屏矩形（含副屏的 (10,-1080,...) 这种坐标）一旦
    //   落盘，下次启动恢复出来就是「打开即假全屏、拖不了边框」（用户反馈
    //   「软件打开就是窗口化全屏状态，无法修改尺寸」）。
    if (IsMonitorFullscreenRect(r)) return;
    nlohmann::json j;
    j["left"] = r.left;
    j["top"] = r.top;
    j["width"] = r.right - r.left;
    j["height"] = r.bottom - r.top;
    j["maximized"] = (wp.showCmd == SW_SHOWMAXIMIZED);
    const std::wstring path = VideoWindowStatePath();
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(
        std::filesystem::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << j.dump();
}

// ── 播放窗口磁吸（与主窗口/音乐窗同一套 10px 吸附）─────────────────────
// 视频窗是独立的 WS_POPUP 顶层窗，标题栏走 HTCAPTION 默认拖动，不参与
// PlayerWindow 的皮肤拖动组。这里在 WM_MOVING/WM_SIZING 里把窗口边缘吸附到
// 工作区与其它 TTPlayer 窗口边缘，和主窗/音乐窗的手感保持一致。
constexpr int kVideoSnapPx = 10;

struct VideoSnapContext {
    HWND self = nullptr;
    RECT work{};
    std::vector<LONG> xs;   // 其它窗口的 left/right
    std::vector<LONG> ys;   // 其它窗口的 top/bottom
};

BOOL CALLBACK CollectVideoSnapTargets(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<VideoSnapContext*>(lp);
    if (!ctx || !hwnd || hwnd == ctx->self || !IsWindowVisible(hwnd) ||
        IsIconic(hwnd))
        return TRUE;
    wchar_t cls[128]{};
    if (!GetClassNameW(hwnd, cls, 128)) return TRUE;
    const bool tt_window =
        !wcscmp(cls, L"TTPlayer_PlayerWnd") ||
        !wcscmp(cls, L"TTPlayer_PlayListWnd") ||
        !wcscmp(cls, L"TTPlayer_LyricWnd") ||
        !wcscmp(cls, L"TTPlayer_EqualizerWnd") ||
        !wcscmp(cls, L"TTPlayerMusicFreeBrowser") ||
        !wcscmp(cls, L"TTPlayerVideoPlayerWnd");
    if (!tt_window) return TRUE;
    RECT r{};
    if (!GetWindowRect(hwnd, &r)) return TRUE;
    ctx->xs.push_back(r.left);
    ctx->xs.push_back(r.right);
    ctx->ys.push_back(r.top);
    ctx->ys.push_back(r.bottom);
    return TRUE;
}

RECT VideoSnapWorkArea(HWND hwnd) {
    RECT r{};
    GetWindowRect(hwnd, &r);
    HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) return mi.rcWork;
    return RECT{0, 0, GetSystemMetrics(SM_CXSCREEN),
                GetSystemMetrics(SM_CYSCREEN)};
}

LONG VideoSnapEdge(LONG value, const std::vector<LONG>& targets) {
    LONG best = 0;
    int best_dist = kVideoSnapPx + 1;
    for (const LONG target : targets) {
        const int delta = static_cast<int>(target - value);
        const int dist = std::abs(delta);
        if (dist <= kVideoSnapPx && dist < best_dist) {
            best = delta;
            best_dist = dist;
        }
    }
    return best;
}

// 拖动：四条边分别找最近的吸附目标，取位移最小的一个作为整窗平移量。
void SnapVideoWindowMoving(HWND hwnd, RECT* rect) {
    if (!hwnd || !rect) return;
    VideoSnapContext ctx;
    ctx.self = hwnd;
    ctx.work = VideoSnapWorkArea(hwnd);
    ctx.xs = {ctx.work.left, ctx.work.right};
    ctx.ys = {ctx.work.top, ctx.work.bottom};
    EnumWindows(CollectVideoSnapTargets, reinterpret_cast<LPARAM>(&ctx));

    LONG best_dx = 0;
    LONG best_dy = 0;
    int best_x = kVideoSnapPx + 1;
    int best_y = kVideoSnapPx + 1;
    for (const LONG target : ctx.xs) {
        for (const LONG edge : {rect->left, rect->right}) {
            const int delta = static_cast<int>(target - edge);
            const int dist = std::abs(delta);
            if (dist <= kVideoSnapPx && dist < best_x) {
                best_x = dist;
                best_dx = delta;
            }
        }
    }
    for (const LONG target : ctx.ys) {
        for (const LONG edge : {rect->top, rect->bottom}) {
            const int delta = static_cast<int>(target - edge);
            const int dist = std::abs(delta);
            if (dist <= kVideoSnapPx && dist < best_y) {
                best_y = dist;
                best_dy = delta;
            }
        }
    }
    OffsetRect(rect, best_dx, best_dy);
}

// 缩放：只吸附正在拖的那条边（与主窗 FUN_004709A2 的行为一致）。
void SnapVideoWindowSizing(HWND hwnd, RECT* rect, WPARAM edge) {
    if (!hwnd || !rect) return;
    VideoSnapContext ctx;
    ctx.self = hwnd;
    ctx.work = VideoSnapWorkArea(hwnd);
    ctx.xs = {ctx.work.left, ctx.work.right};
    ctx.ys = {ctx.work.top, ctx.work.bottom};
    EnumWindows(CollectVideoSnapTargets, reinterpret_cast<LPARAM>(&ctx));

    const int min_w = 320;
    const int min_h = 180;
    switch (edge) {
        case WMSZ_LEFT:
            if (rect->right - (rect->left + VideoSnapEdge(rect->left, ctx.xs)) >=
                min_w)
                rect->left += VideoSnapEdge(rect->left, ctx.xs);
            break;
        case WMSZ_RIGHT:
            if ((rect->right + VideoSnapEdge(rect->right, ctx.xs)) - rect->left >=
                min_w)
                rect->right += VideoSnapEdge(rect->right, ctx.xs);
            break;
        case WMSZ_TOP:
            if (rect->bottom - (rect->top + VideoSnapEdge(rect->top, ctx.ys)) >=
                min_h)
                rect->top += VideoSnapEdge(rect->top, ctx.ys);
            break;
        case WMSZ_BOTTOM:
            if ((rect->bottom + VideoSnapEdge(rect->bottom, ctx.ys)) - rect->top >=
                min_h)
                rect->bottom += VideoSnapEdge(rect->bottom, ctx.ys);
            break;
        case WMSZ_TOPLEFT:
            if (rect->right - (rect->left + VideoSnapEdge(rect->left, ctx.xs)) >= min_w)
                rect->left += VideoSnapEdge(rect->left, ctx.xs);
            if (rect->bottom - (rect->top + VideoSnapEdge(rect->top, ctx.ys)) >= min_h)
                rect->top += VideoSnapEdge(rect->top, ctx.ys);
            break;
        case WMSZ_TOPRIGHT:
            if ((rect->right + VideoSnapEdge(rect->right, ctx.xs)) - rect->left >= min_w)
                rect->right += VideoSnapEdge(rect->right, ctx.xs);
            if (rect->bottom - (rect->top + VideoSnapEdge(rect->top, ctx.ys)) >= min_h)
                rect->top += VideoSnapEdge(rect->top, ctx.ys);
            break;
        case WMSZ_BOTTOMLEFT:
            if (rect->right - (rect->left + VideoSnapEdge(rect->left, ctx.xs)) >= min_w)
                rect->left += VideoSnapEdge(rect->left, ctx.xs);
            if ((rect->bottom + VideoSnapEdge(rect->bottom, ctx.ys)) - rect->top >= min_h)
                rect->bottom += VideoSnapEdge(rect->bottom, ctx.ys);
            break;
        case WMSZ_BOTTOMRIGHT:
            if ((rect->right + VideoSnapEdge(rect->right, ctx.xs)) - rect->left >= min_w)
                rect->right += VideoSnapEdge(rect->right, ctx.xs);
            if ((rect->bottom + VideoSnapEdge(rect->bottom, ctx.ys)) - rect->top >= min_h)
                rect->bottom += VideoSnapEdge(rect->bottom, ctx.ys);
            break;
        default:
            break;
    }
}

// 刷新「最后操作时间」并在隐藏时唤出控制条。
// ★ 调用方必须是有意义的输入：明确点击/按键，或 WM_TIMER 轮询到真实光标位移。
//   WM_MOUSEMOVE **不再无条件调用**：hide 时若改变渲染子窗口几何，Windows 会
//   投递一条伪 WM_MOUSEMOVE，旧实现立刻把刚隐藏的控制条唤回（真机日志
//   hide/show 同一秒成对出现，每 2~3 秒一轮，正是「隔几秒闪烁一次」）。
//   旧的「800ms 时间节流」也已废弃：它每 800ms 仍续一次命，2 秒阈值永远
//   达不到，反而让控制条一直不消失。
void TouchInput(PlayerState* st) {
    if (!st) return;
    st->last_input = GetTickCount();
    if (st->controls_hidden) {
        st->controls_hidden = false;
        LayoutPlayer(st);
        InvalidateRect(st->hwnd, nullptr, FALSE);
        AppendUiLog("CONTROLS show (input)");
    }
}

// 进度条 / 音量条命中区比轨道大一圈，否则 6px 高的轨道根本点不中。
bool PtInInflated(const RECT& r, const POINT& p, int dy) {
    RECT hit = r;
    InflateRect(&hit, 2, dy);
    return PtInRect(&hit, p) != FALSE;
}


int HitTestId(PlayerState* st, const POINT& p) {
    if (ControlsHidden(st)) return 0;
    if (PtInRect(&st->close_btn, p)) return 1;
    if (PtInRect(&st->play_btn, p)) return 2;
    if (PtInRect(&st->vol_btn, p)) return 3;
    if (PtInRect(&st->fs_btn, p)) return 4;
    if (PtInRect(&st->source_btn, p)) return 7;
    if (PtInRect(&st->episode_btn, p)) return 8;
    if (PtInInflated(st->progress, p, 14)) return 5;
    if (PtInInflated(st->vol_slider, p, 11)) return 6;
    return 0;
}

// NaN / Inf 保护：后端在时长未知时返回 NaN，不能让它进入任何算术。
double SafeTime(double s) {
    return (std::isfinite(s) && s > 0.0) ? s : 0.0;
}

double EffectiveDuration(const PlayerState* st);

// 显示位置唯一出口。任何来源（后端 / 网页 / 本地时钟）都必须夹在 [0, 片长]：
// 用户反馈「进度条比实际远很多」——实测截图 2:11:29 / 1:32:03，位置比片长
// 还多 39 分钟，日志里 REBUILD pos=7964.8 而片长只有 5523。根因是 MF 在
// HLS 代理流上偶尔把原始 TS 的**绝对时间戳**当成「会话内相对时间」返回，
// 旧代码 seek_offset + raw 把两段直接相加，位置就此冲出片长。
double CurrentPosition(const PlayerState* st) {
    if (!st) return 0.0;
    const double raw_pos =
        st->web_mode ? SafeTime(st->web_state.position)
                     : SafeTime(st->play_clock_base);
    const double dur = EffectiveDuration(st);
    // 片长已知时绝不显示超过片长的位置（尾帧允许 0.5s 误差不被 clamp）。
    return dur > 0.0 ? std::min(raw_pos, dur) : raw_pos;
}

// 统一取时长：后端有限正值优先，否则用 HLS 分段 #EXTINF 累加出的 hint；
// web 模式用页面回推的 <video>.duration。
double EffectiveDuration(const PlayerState* st) {
    if (!st) return 0.0;
    if (st->web_mode) {
        const double d = SafeTime(st->web_state.duration);
        return d > 0.0 ? d : SafeTime(st->duration_hint);
    }
    if (st->backend) {
        const double d = SafeTime(st->backend->GetDuration());
        if (d > 0.0) return d;
    }
    return SafeTime(st->duration_hint);
}

// 所有「换起点」路径统一重置时间基准。last_backend_pos 必须一并清掉：
// 否则新源的绝对时间戳会被当成旧源 raw 的增量冲进播放位置。
void ResetPlayClock(PlayerState* st, double target) {
    if (!st) return;
    st->seek_offset = target;
    st->play_clock_base = target;
    st->play_clock_tick = GetTickCount();
    st->last_backend_pos = -1.0;
    st->last_backend_delta = 0.0;
    st->last_raw_delta = 0.0;
    st->rejected_delta_count = 0;
    st->data_gate_since = 0;
    st->raw_origin = -1.0;             // 待首次采样建立锚点
    st->clock_at_origin = target;
    st->ad_break_tick = 0;             // 换起点：清广告插播状态
    st->backend_clock_usable = false;
    st->last_backend_progress_tick = st->play_clock_tick;
    st->stall_last_pos = -1.0;
    st->stall_ticks = 0;
    // 换起点（seek/换源/换集/重建）：缓冲条重新起算，否则「只进不退」的
    // 单调钳制会把旧位置的缓冲末端一直画在新位置上。
    st->buffer_end_sec = 0.0;
}

// 本地 HLS 代理输出的 /stream.ts（chunked 或带 Range）→ MF 的
// SetCurrentTime 对它不可靠 / 无效（真机日志反复验证）。这类线路一律走
// 「按起点重开会话」，而不是盲调 backend->Seek。
bool NeedsRestartSeek(const PlayerState* st) {
    return st && !st->web_mode && !st->protocol_media_url.empty() &&
           st->protocol_media_url.find(L"/stream.ts") != std::wstring::npos;
}

// 用 /s/<秒>/stream.ts 重开代理会话：ttp_v_hls.dll 按 #EXTINF 累加定位到
// 目标时间所在分片，从该分片开始输出；MF 重新 Open 后画面本身就在目标处。
// 这是无 Range / AES-128 HLS 唯一真正可拖动的方案（旧 Task 7）。
bool RestartProxyAt(PlayerState* st, double target, bool full_reset = false) {
    if (!st || !st->backend || !st->video_host) return false;
    // ★ 2026-12-10 17:30：广告结束后声音回到正片、画面停在广告最后一帧。
    //   普通 seek 只 Open 新 URL，MF 可能沿用旧渲染器的最后一帧；广告/恢复
    //   这类「画面轨道已停、音频轨道还在」的场景必须 Close+隐藏宿主+重开，
    //   强制重建视频输出面，否则音频继续走新时间轴而视频仍是旧帧。
    if (full_reset) {
        AppendUiLog("SEEK restart full-reset (close renderer) target=" +
                    std::to_string(target));
        st->backend->Close();
        ShowWindow(st->video_host, SW_HIDE);
    }
    const std::wstring tail = L"/stream.ts";
    std::wstring url = st->protocol_media_url;
    const std::size_t at = url.rfind(tail);
    if (at == std::wstring::npos) return false;
    // URL 带 tick 后缀（DLL 只读 /s/ 后第一段秒数，忽略后面的段）：
    // 每次跳转地址都唯一，避免 WinINet 缓存导致「第二次跳同一位置没反应」。
    wchar_t prefix[96]{};
    swprintf_s(prefix, L"/s/%.3f/%lu", target,
               static_cast<unsigned long>(GetTickCount()));
    url.replace(at, tail.size(), std::wstring(prefix) + tail);

    ResetPlayClock(st, target);
    st->opened_ok = st->backend->Open(st->video_host, url, {});
    if (!st->opened_ok) {
        AppendUiLog("SEEK restart open FAILED target=" +
                    std::to_string(static_cast<int>(target)));
        return false;
    }
    if (full_reset) ShowWindow(st->video_host, SW_SHOW);
    st->backend->Play();
    st->playing = true;
    st->user_paused = false;   // 重开/跳转即恢复播放（拖进度条后本该继续播）
    st->got_ready = true;
    st->error_text.clear();
    st->last_seek_tick = GetTickCount();   // 重开到新起点，预判冷却
    AppendUiLog("SEEK restart target=" + std::to_string(target) +
                " url=" + RedactUrl(core::WideToUtf8(url)));
    return true;
}

// 播放控制统一入口：web 形态驱动页面 <video>；本地代理流按起点重启会话；
// 其它（本地文件 / 可 Range 直链）仍走 MF SetCurrentTime。
void SeekTo(PlayerState* st, double seconds) {
    if (!st || !std::isfinite(seconds) || seconds < 0.0) return;
    const double dur = EffectiveDuration(st);
    const double target = dur > 0.0 ? std::min(seconds, dur) : seconds;
    bool restarted = false;
    if (st->web_mode) {
        if (st->web_host) st->web_host->Seek(target);
        st->web_state.position = target;   // 乐观更新，避免滑块回弹
    } else if (NeedsRestartSeek(st)) {
        restarted = RestartProxyAt(st, target);
        if (!restarted && st->backend) st->backend->Seek(target);
    } else if (st->backend) {
        st->backend->Seek(target);
        ResetPlayClock(st, target);
    }
    char t[240];
    std::snprintf(t, sizeof(t),
                  "SEEK target=%.1f dur=%.1f mode=%s restart=%d", target, dur,
                  st->web_mode ? "web" : "native", restarted ? 1 : 0);
    AppendUiLog(t);
    st->last_seek_tick = GetTickCount();   // seek 后前方就绪暂缺，预判冷却
}

// ── 窗口显著放大后重建渲染引擎（糊屏根治，用户多次反馈的核心问题）──────
// 「小窗口播放放大就很糊，大窗口切源再播放就很清晰」：MediaEngine 按打开时
// 的呈现状态工作，放大后不重新协商/呈现窗口不跟随，画面是小尺寸拉伸 → 糊；
// 而「切源再播」= Close+Open 重建引擎，必然清晰。既然重建是被反复验证有效
// 的动作，就在**显著放大时主动重建**（拖进度条同款成熟路径 RestartProxyAt），
// seek 回当前位置续播。防抖 8s，缩小不重建（缩小不糊，重建只会闪）。
bool RebuildRendererAt(PlayerState* st, double pos, int old_w, int old_h,
                       int new_w, int new_h, bool force) {
    if (!st || st->web_mode || !st->backend || !st->video_host) return false;
    if (!st->got_ready || st->dragging_progress) return false;
    // 放大重建走防抖；恢复流程（force）不受 8s 限制但仍用 tick 防止重入。
    if (!force && GetTickCount() - st->last_rebuild_tick < 8000) return false;
    if (pos < 1.0) return false;   // 还没播就不用续
    st->last_rebuild_tick = GetTickCount();
    char t[240];
    std::snprintf(t, sizeof(t),
                  "REBUILD pos=%.1f %dx%d -> %dx%d force=%d", pos, old_w,
                  old_h, new_w, new_h, force ? 1 : 0);
    AppendUiLog(t);
    if (NeedsRestartSeek(st)) {
        // 本地代理流（HLS）：拖进度条同款——按起点重开会话，秒级续播。
        // ⚠ 这是「换源/恢复后从头开始」的关键：不带 /s/ 起点重开的流，
        //   MF 的 SetCurrentTime 在 chunked 流上无效，只能按起点重开。
        // force（广告结束 / 卡住恢复）必须走 full-reset，彻底拆掉旧渲染器；
        // 普通放大重建 / 用户拖动只 Open 新 URL 即可，避免多余闪烁。
        return RestartProxyAt(st, pos, /*full_reset=*/force);
    }
    // 直链 / 本地文件：直接 Close+Open+Seek 续播。
    std::wstring url = st->protocol_media_url;
    if (url.empty() && st->source_index >= 0 &&
        st->source_index < static_cast<int>(st->sources.size()))
        url = st->sources[st->source_index].url;
    if (url.empty()) return false;
    st->backend->Close();
    st->opened_ok = st->backend->Open(st->video_host, url, {});
    if (!st->opened_ok) {
        AppendUiLog("REBUILD open FAILED");
        return false;
    }
    st->backend->Seek(pos);
    st->backend->Play();
    ResetPlayClock(st, pos);
    st->last_seek_tick = GetTickCount();
    st->playing = true;
    st->user_paused = false;   // 重建即继续播，暂停标记不能残留（否则后续判定全被跳过）
    st->got_ready = true;
    st->buffering = false;
    st->error_text.clear();
    ShowWindow(st->video_host, SW_SHOW);
    InvalidateRect(st->hwnd, nullptr, FALSE);
    return true;
}

bool IsPlayingNow(const PlayerState* st) {
    if (!st) return false;
    if (st->web_mode) return st->web_state.playing;
    return st->backend && st->backend->IsPlaying();
}

// 自动换源请求统一从这里投递：同时记录 reason/tick，恢复时可撤销。
void QueueAutoSwitch(PlayerState* st, HWND hwnd, const char* reason) {
    if (!st || !hwnd) return;
    const std::string r = reason ? reason : "recover";
    st->pending_switch_reason = r;
    st->pending_switch_tick = GetTickCount();
    char* payload = _strdup(r.c_str());
    if (!PostMessageW(hwnd, WM_USER + 18, 0,
                      reinterpret_cast<LPARAM>(payload))) {
        free(payload);
        st->pending_switch_reason.clear();
        st->pending_switch_tick = 0;
    }
}

// 播放已恢复 / 用户操作 / 换起点：撤销尚未执行的自动换源，并清预判计数。
void CancelPendingSwitch(PlayerState* st, const char* where) {
    if (!st) return;
    st->ahead_empty_ticks = 0;
    if (st->pending_switch_reason.empty()) return;
    AppendUiLog(std::string("SWITCH cancel (") + (where ? where : "recover") +
                ") reason=" + st->pending_switch_reason);
    st->pending_switch_reason.clear();
    st->pending_switch_tick = 0;
}

// ── 播放卡住 / 断流 / 缓冲超时的统一自动恢复 ─────────────────────────────
// 预算内原地重开（同代理 URL，seek 回当前位置——用户已验证「重开就好使」）；
// 预算耗尽或重开失败 → 投递 WM_USER+18 由 WndProc 执行自动换源（OpenSourceAt
// 的声明只能在匿名 namespace 之外，这里不能直接调，否则 C2668/C3861）。
// 定义必须在 AdvancePlayClock 之前（同匿名块，调用点可见）。
// 调用方：AdvancePlayClock 的 STALL 兜底、WM_USER+16 缓冲超时、
// WM_USER+3 提前断流、WM_USER+2841 轮询超时。
void AutoRecoverPlayback(PlayerState* st, const char* reason) {
    if (!st || st->web_mode || !st->backend || !st->video_host) return;
    // ★ 用户主动暂停时绝不恢复：重建会 Play() 并抢占进度，等于「暂停被
    //   偷偷恢复 + 换源」（用户反馈）。恢复动作只在播放意图存在时才有意义。
    if (st->user_paused) {
        AppendUiLog(std::string("RECOVER skip user-paused reason=") + reason);
        return;
    }
    const double pos = CurrentPosition(st);
    // ★ 2026-12-10：先在同一条线路上重开续播，只有多次重载仍失败才换源。
    //   冷却避免 250ms 定时器把同一卡顿连续重开十几次（重建风暴）。
    const DWORD now = GetTickCount();
    if (st->last_recover_tick != 0 &&
        now - st->last_recover_tick < kRecoverCooldownMs) {
        AppendUiLog(std::string("RECOVER skip cooldown reason=") + reason);
        return;
    }
    if (st->recover_budget > 0 &&
        st->source_reload_count < kMaxSameSourceReloads &&
        !st->protocol_media_url.empty()) {
        --st->recover_budget;
        ++st->source_reload_count;
        st->last_recover_tick = now;
        char t[240];
        std::snprintf(t, sizeof(t),
                      "RECOVER %s budget=%d reload=%d/%d pos=%.1f",
                      reason, st->recover_budget, st->source_reload_count,
                      kMaxSameSourceReloads, pos);
        AppendUiLog(t);
        st->buffering = false;
        // ★ 优先按当前源重新加载并**续播到当前位置**：旧实现只 Open 不 seek，
        //   chunked 代理流上 MF 的 SetCurrentTime 无效 → 从头开始（用户反馈）。
        //   RebuildRendererAt 的代理路径按 /s/<pos> 起点重开 = 拖进度条同款。
        if (RebuildRendererAt(st, pos, 0, 0, 0, 0, /*force=*/true)) return;
        AppendUiLog(std::string("RECOVER rebuild FAILED reason=") + reason);
    }
    // 多次同源重载耗尽 / 原地重开失败 → 请求自动换下一条线路（带时长校验基准）。
    if (st->sources.size() > 1 && st->source_index >= 0 &&
        st->auto_source_tried + 1 < static_cast<int>(st->sources.size())) {
        AppendUiLog(std::string("RECOVER request switch reason=") + reason);
        QueueAutoSwitch(st, st->hwnd, reason);
        return;
    }
    AppendUiLog(std::string("RECOVER give_up reason=") + reason);
}

// ── 多源速度对比（用户需求：内部应有不同源的速度对比）─────────────────────
// READY 后后台探测一次所有 m3u8 候选源：GET 列表（计时 + 解析 EXTINF 总时长）
// → GET 首个分片（计时 → kbps）。结果经 WM_USER+19 合并进 source_speeds，
// 供自动换源选优（时长匹配 + 速度最快）。
struct SourceSpeedResult {
    int index = -1;
    int kbps = -1;
    double dur = 0.0;
    int list_ms = 0;
    int seg_ms = 0;
};

// EXTINF 总时长；master 列表（#EXT-X-STREAM-INF）没有 EXTINF → 取第一个
// 子列表再解析一层（与 ProbeHlsDuration 同规则）。
double ParsePlaylistDuration(const std::string& text) {
    double total = 0.0;
    size_t pos = 0;
    while ((pos = text.find("#EXTINF:", pos)) != std::string::npos) {
        pos += 8;
        const double v = std::atof(text.c_str() + pos);
        if (v > 0.0) total += v;
    }
    return total;
}

// m3u8 内第一条分片地址（绝对 / 根路径 / 相对三种拼接）。
std::string FirstSegmentUrl(const std::string& base, const std::string& text) {
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        pos = eol + 1;
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("http://", 0) == 0 || line.rfind("https://", 0) == 0)
            return line;
        const size_t scheme = base.find("://");
        if (!line.empty() && line[0] == '/') {
            const size_t host_end = base.find('/', scheme + 3);
            return base.substr(0, host_end == std::string::npos
                                      ? base.size() : host_end) + line;
        }
        const size_t slash = base.find_last_of('/');
        return base.substr(0, slash == std::string::npos ? base.size()
                                                         : slash + 1) + line;
    }
    return {};
}

void StartSourceSpeedProbe(PlayerState* st) {
    if (!st || st->speed_probe_started || st->sources.size() < 2) return;
    st->speed_probe_started = true;
    struct Job {
        int index;
        std::wstring url;
        std::map<std::string, std::string> headers;
    };
    std::vector<Job> jobs;
    for (std::size_t i = 0; i < st->sources.size(); ++i) {
        if (static_cast<int>(i) == st->source_index) continue;
        // 只测 m3u8（分片结构才能测分片速度；mp4 直链无从拆分）。
        // LooksLikeHlsUrl 的声明在本函数之后不可见，这里就地判断。
        std::wstring lower = st->sources[i].url;
        std::transform(lower.begin(), lower.end(), lower.begin(), towlower);
        if (lower.find(L".m3u8") == std::wstring::npos) continue;
        jobs.push_back({static_cast<int>(i), st->sources[i].url,
                        st->open_headers});
    }
    if (jobs.empty()) return;
    const HWND hwnd = st->hwnd;
    AppendUiLog("SPEED probe start candidates=" + std::to_string(jobs.size()));
    std::thread([jobs, hwnd] {
        std::vector<SourceSpeedResult>* results = nullptr;
        try {
        Sleep(2000);   // 让首播缓冲先跑起来，别抢开局带宽
        results = new std::vector<SourceSpeedResult>();
        results->resize(jobs.size());
        // 2 线程并行分摊：既快又不过多抢占播放带宽。
        std::atomic<std::size_t> cursor{0};
        auto worker = [&] {
            ttplayer::musicfree::ScopedHttpTimeout guard(6000);
            for (;;) {
                const std::size_t i = cursor.fetch_add(1);
                if (i >= jobs.size()) return;
                const Job& job = jobs[i];
                SourceSpeedResult r;
                r.index = job.index;
                try {
                    ttplayer::musicfree::NetworkConfig cfg;
                    const auto t0 = GetTickCount64();
                    std::string list = ttplayer::musicfree::DownloadText(
                        core::WideToUtf8(job.url), cfg, job.headers);
                    r.list_ms = static_cast<int>(GetTickCount64() - t0);
                    if (list.find("#EXTM3U") == std::string::npos) {
                        (*results)[i] = r;
                        continue;
                    }
                    r.dur = ParsePlaylistDuration(list);
                    std::string seg_url = FirstSegmentUrl(
                        core::WideToUtf8(job.url), list);
                    if (r.dur <= 0.0 &&
                        list.find("#EXT-X-STREAM-INF") != std::string::npos &&
                        !seg_url.empty()) {
                        // master 列表：取第一个子列表再解析时长。
                        list = ttplayer::musicfree::DownloadText(
                            seg_url, cfg, job.headers);
                        r.dur = ParsePlaylistDuration(list);
                        seg_url = FirstSegmentUrl(seg_url, list);
                    }
                    if (!seg_url.empty()) {
                        const auto t1 = GetTickCount64();
                        const auto bytes = ttplayer::musicfree::DownloadBinary(
                            seg_url, cfg, job.headers);
                        r.seg_ms = static_cast<int>(GetTickCount64() - t1);
                        if (r.seg_ms > 0 && !bytes.empty())
                            r.kbps = static_cast<int>(
                                bytes.size() * 8 / r.seg_ms);
                    }
                } catch (...) {
                    // 单源探测失败不影响其它源。
                }
                (*results)[i] = r;
            }
        };
        std::thread w1(worker), w2(worker);
        w1.join();
        w2.join();
        if (!PostMessageW(hwnd, WM_USER + 19, 0,
                          reinterpret_cast<LPARAM>(results))) {
            delete results;
            results = nullptr;
        }
        } catch (const std::exception& e) {
            AppendUiLog(std::string("EXC speed probe: ") + e.what());
            delete results;
        } catch (...) {
            AppendUiLog("EXC speed probe: unknown");
            delete results;
        }
    }).detach();
}

// 自动换源的时长基准：优先当前源已解析出的时长；当前源还没出画面/时长未知
// 时用前一次自动换源保存的基准（连续换源链中间源失败时尤其重要）。
double AutoSwitchExpectDuration(const PlayerState* st) {
    if (!st) return 0.0;
    const double cur = EffectiveDuration(st);
    return cur > 0.0 ? cur : st->switch_expect_dur;
}

// 自动换源选优：时长已知的匹配源优先；时长未知的源只能在没有匹配源时
// 兜底；时长明确不匹配的源直接排除。全部不合适返回 -1 —— 绝不顺序切到
// 下一条来绕过时长校验（用户反馈：切到总时长差很多、疑似别的剧集的源）。
int PickNextSource(const PlayerState* st, double expect_dur) {
    if (!st) return -1;
    const int count = static_cast<int>(st->sources.size());
    if (count < 2 || st->source_index < 0) return -1;
    int best = -1;
    int best_score = -1;
    int best_tier = 2;   // 0=时长明确匹配，1=时长未知，2=不可用
    for (int i = 0; i < count; ++i) {
        if (i == st->source_index) continue;
        const bool have_speed =
            i < static_cast<int>(st->source_speeds.size());
        const int kbps = have_speed ? st->source_speeds[i].kbps : -1;
        const double dur = have_speed ? st->source_speeds[i].dur : 0.0;
        int tier = 0;
        if (expect_dur > 0.0 && dur > 0.0) {
            const double diff = std::fabs(dur - expect_dur);
            // 同一内容的多线路时长应基本一致：差 >5% 且 >60s 视为不同内容。
            if (diff > 60.0 && diff > expect_dur * 0.05) continue;
        } else if (expect_dur > 0.0) {
            tier = 1;   // duration 未知：可以兜底，但排在匹配源之后
        }
        const int score = kbps >= 0 ? kbps : 0;   // 无测速数据视为最慢
        if (tier < best_tier || (tier == best_tier && score > best_score)) {
            best_tier = tier;
            best_score = score;
            best = i;
        }
    }
    return best;
}

// 250ms 定时器调用：显示位置只在「后端播放位置确实前进」时前进。
// 之前用纯本地单调时钟，视频卡住时计时照样走（用户反馈）；直接读
// backend->GetCurrentTime() 又会碰到 HLS 代理流上的 TS 绝对时间戳跳变
//（旧代码 seek_offset + raw 把两段相加 → 2:11:29 / 1:32:03）。
// 现在只采用「两次采样之间的合理增量」：卡顿时增量为 0 → 进度停住；
// 绝对时间戳跳变 → 只重建基准，不把跳变量加进显示时间。
void AdvancePlayClock(PlayerState* st) {
    if (!st) return;
    const DWORD now = GetTickCount();
    const double raw_now = st->backend ? st->backend->GetPosition() : 0.0;
    const bool raw_sane = std::isfinite(raw_now) && raw_now >= 0.0;

    // ★ 2026-12-09：每拍把「真实显示位置」上报给协议插件。HLS 代理必须
    //   用它区分「网络预读前沿」和「播放前沿」：缓存逐出只删真正播过的片，
    //   缓冲统计从显示位置起算。否则 MF 预读把 served 冲到片尾后，会把正在
    //   播的片误删（自愈死循环）+ pct=0（数据闸门冻结）→ 卡住/重建/换源。
    //   节流到 250ms 一拍；报告失败在插件侧被吞掉，绝不影响 UI 线程。
    if (st->proto_session && st->got_ready && !st->user_paused) {
        VideoProtocolRegistry::ReportPlayPos(st->proto_session,
                                             CurrentPosition(st));
    }

    // ── 卡住诊断（2026-11-25 用户反馈「播放一会卡住、无缓冲提示、不继续」）──
    // 按后端原始位置判断：它不动 = 数据没在流。raw 恒 0 的 chunked 流不适用
    // 本探测（走本地兜底 + MF 事件 / 前方就绪轮询），否则会把正常播放误判为
    // 卡住。4s（16×250ms）提示「正在缓冲」；6s（24×）原地重开。
    if (!st->web_mode && st->got_ready && st->playing && !st->user_paused &&
        !st->dragging_progress &&
        (st->backend_clock_usable || (raw_sane && raw_now > 0.0))) {
        const double pos = raw_sane ? raw_now : 0.0;
        if (st->stall_last_pos >= 0.0 &&
            std::abs(pos - st->stall_last_pos) < 0.05) {
            ++st->stall_ticks;
            if (st->stall_ticks >= 16 && !st->buffering) {
                st->buffering = true;
                st->buffering_tick = GetTickCount();
                AppendUiLog("STALL hint buffering pos=" +
                            std::to_string(pos));
                InvalidateRect(st->hwnd, nullptr, FALSE);
            }
            if (st->stall_ticks >= 24) {   // 6s：优先当前源重新加载
                st->stall_ticks = 0;
                // 与「缓冲超时 10s」路径互斥：MF 已发 WAITING/STALLED 进入
                // buffering 时走那条单一路径，避免两个计时器并发耗光重载
                // 预算 → 频繁换源（用户反馈）。
                if (!st->buffering) {
                    AppendUiLog("STALL recover pos=" + std::to_string(pos));
                    AutoRecoverPlayback(st, "stall");
                }
                return;
            }
        } else {
            // 位置在走 = 数据在流：复位计数；顺带清掉进度判断置的缓冲提示。
            st->stall_last_pos = pos;
            st->stall_ticks = 0;
            if (st->buffering) {
                st->buffering = false;
                AppendUiLog("BUFFERING off (progress resumed) pos=" +
                            std::to_string(pos));
                InvalidateRect(st->hwnd, nullptr, FALSE);
            }
            // 数据/声音已回来：撤销之前因 pct==0 排队的自动换源。
            CancelPendingSwitch(st, "progress-resumed");
        }
    } else {
        st->stall_last_pos = -1.0;
        st->stall_ticks = 0;
    }

    // ★ 只有「真正出画面之后」才推进度：MF 在 Open() 后立刻 IsPlaying() 就为真，
    //   但首帧可能还没到（解析/缓冲中），旧逻辑会让进度条在 00:00/--:-- 时就
    //   自己往前跑。buffering 时同样冻结。
    if (st->play_clock_tick == 0 || st->web_mode || !st->got_ready ||
        !IsPlayingNow(st) || st->buffering) {
        st->play_clock_tick = now;
        return;
    }
    const double elapsed =
        std::max(0.0, std::min(static_cast<double>(now - st->play_clock_tick) /
                                   1000.0,
                               1.0));
    const double dur = EffectiveDuration(st);
    auto clamp_pos = [st, dur]() {
        if (dur > 0.0) st->play_clock_base = std::min(st->play_clock_base, dur);
        if (st->play_clock_base < 0.0) st->play_clock_base = 0.0;
    };

    if (!st->backend || !raw_sane) {
        st->play_clock_tick = now;
        return;
    }
    // ★ 数据闸门（2026-11-27 16:35 日志实证）：MF 的 presentation clock
    //   在画面冻结时仍可能继续走，raw 增量因此不是可靠进度。协议代理明确
    //   报告「前方 0 缓冲」时，即使 raw 在涨也冻结显示位置，等数据恢复。
    //   pct=-1（未知协议/旧插件）不冻结，保持兼容性。
    if (st->proto_session && st->buffer_percent == 0 &&
        st->buffer_end_sec <= CurrentPosition(st) + 0.5) {
        st->last_raw_delta = 0.0;
        st->play_clock_tick = now;
        // ★ 2026-12-02 逃生阀：冻结只能用于「画面真卡住时别让时间空跑」，
        //   不能变成永久锁死。真机 13:59:45-14:20 冻了 20 分钟（HLS 缓存被
        //   误逐出、代理自愈死循环）。3s 仍无数据就主动重建当前源。
        //   流畅优先：HLS 侧缓存逐出已重构（不再凿洞），正常播放不应触发；
        //   这里只是最后兜底，且一次恢复周期只做一次，避免和 STALL / 缓冲
        //   超时预算互相抢。
        if (st->data_gate_since == 0) st->data_gate_since = now;
        else if (now - st->data_gate_since > 3000) {
            st->data_gate_since = 0;
            if (!st->buffering && !st->error_retried) {
                AppendUiLog(std::string("DATA-GATE frozen 3s -> recover pos=") +
                            std::to_string(CurrentPosition(st)));
                AutoRecoverPlayback(st, "data-gate-frozen");
            }
        }
        return;
    }
    st->data_gate_since = 0;   // 数据已恢复：撤销冻结计时
    // 老式 chunked 流：GetCurrentTime 恒 0，拿不到增量。保留本地兜底，
    // 但代理明确报告「前方 0 缓冲」（pct==0）时冻结，避免网络卡顿空跑。
    if (!st->backend_clock_usable && raw_now <= 0.0) {
        // ★ 2026-12-07 防呆：代理已经服务在别处（served 与显示位置差
        // >30s）时，本地兜底只会让进度条从错误起点空跑——真机日志出现
        // 过 pos=0 / served=679.5 / raw 无效的「画面停住、时间照走」。
        // 此时冻结并在 3s 后按预算恢复，不把本地时钟当作播放证据。
        const double served_pos =
            VideoProtocolRegistry::PollServedPos(st->proto_session);
        if (st->proto_session && served_pos >= 0.0 &&
            std::abs(served_pos - CurrentPosition(st)) > 30.0) {
            st->play_clock_tick = now;
            if (st->data_gate_since == 0) st->data_gate_since = now;
            else if (now - st->data_gate_since > 3000 &&
                     !st->buffering && !st->error_retried) {
                st->data_gate_since = 0;
                AppendUiLog(std::string("CLOCK mismatch -> recover pos=") +
                            std::to_string(CurrentPosition(st)) +
                            " served=" + std::to_string(served_pos));
                AutoRecoverPlayback(st, "clock-mismatch");
            }
            return;
        }
        if (st->buffer_percent != 0) st->play_clock_base += elapsed;
        clamp_pos();
        st->play_clock_tick = now;
        return;
    }
    // 换源 / 跳转 / 首帧后：建立绝对锚点，不推进。
    // ★ 2026-12-04 进度矫正：MF 对本地代理流可能返回两种 raw 语义——
    //   ① 会话内时间（从 0 开始，seek 后重开会话时常见）；
    //   ② 媒体时间（接近 seek 目标，但可能已回退到更早的关键帧）。
    //   旧实现一律按 ① 处理（pos 从拖动目标起算），② 场景就会多出
    //   「关键帧回退」那一段（真机 1418.8 vs 1406.6，差 12.2s），用户看到
    //   进度条比实际画面超前。这里用「raw 明显 >1s 且与目标接近」识别 ②，
    //   直接把显示位置校正到 raw，保证进度条反映实际画面位置。
    if (st->raw_origin < 0.0) {
        if (raw_now <= 1.0 && st->play_clock_base > 5.0) {
            // raw 太小：新会话可能从 0 起算，等它涨过 1s 再判断，避免把
            // 「会话第 0 秒」误当成媒体第 0 秒。
            st->last_backend_pos = raw_now;
            st->play_clock_tick = now;
            return;
        }
        st->last_backend_pos = raw_now;
        st->raw_origin = raw_now;
        st->clock_at_origin = st->play_clock_base;
        if (raw_now > 1.0 &&
            std::abs(raw_now - st->play_clock_base) < 30.0) {
            st->play_clock_base = raw_now;      // ② 媒体时间：校正关键帧回退
            st->clock_at_origin = raw_now;
        }
        st->last_backend_delta = 0.0;
        st->play_clock_tick = now;
        return;
    }
    const double delta = raw_now - st->last_backend_pos;
    st->last_raw_delta = delta;
    // 单次最大可信增量：正常 250ms 一拍约 0.25s，给 3 倍余量；
    // 超过就当作 TS 绝对时间戳跳变/回退，只重建基准。
    const double max_delta =
        std::min(2.0, std::max(0.75, elapsed * 3.0 + 0.25));
    if (delta >= 0.0 && delta <= max_delta) {
        // ★ 绝对值锚定：严格跟随后端真实位置，卡顿被拒绝的增量不会累积成
        //   漂移。raw 停住时 pos 自然停住；raw 恢复后立刻回到正确位置。
        if (st->raw_origin >= 0.0) {
            st->play_clock_base =
                st->clock_at_origin + (raw_now - st->raw_origin);
        } else {
            st->play_clock_base += delta;   // 兜底（理论上不会走到）
        }
        st->last_backend_delta = delta;
        if (delta > 0.0) {
            st->backend_clock_usable = true;
            st->last_backend_progress_tick = now;
        }
        clamp_pos();
    } else {
        // 卡住（delta==0 已在上面处理）、回退或跳变：重建锚点，保持当前
        // 显示位置不变，绝不把跳变量灌进进度。
        st->raw_origin = raw_now;
        st->clock_at_origin = st->play_clock_base;
        st->last_backend_delta = 0.0;
        if (delta < -0.05 || delta > max_delta) ++st->rejected_delta_count;

        // ★ 广告插播检测（2026-12-07 用户反馈「广告播完卡在广告画面、
        //   声音继续走」）：广告片带独立时间轴，raw 会大幅回退（真机
        //   1688→15.2，回退 1673s）。广告播完 raw 再大幅前进回正片时间轴，
        //   但 MF 的视频渲染器常停在广告最后一帧（音频轨道独立继续）。
        //   检测「大幅回退 → 大幅前进」即广告结束，重建一次渲染器让画面
        //   重新同步；限频 20s，避免连续广告反复重建。
        if (delta < -120.0) {
            if (st->ad_break_tick == 0) {
                AppendUiLog("AD break raw=" + std::to_string(raw_now) +
                            " delta=" + std::to_string(delta));
            }
            st->ad_break_tick = now;
        } else if (st->ad_break_tick != 0 && delta > 120.0) {
            st->ad_break_tick = 0;
            if (!st->user_paused &&
                now - st->ad_resync_tick > 20000) {
                st->ad_resync_tick = now;
                const double ad_pos = CurrentPosition(st);
                AppendUiLog("AD ended -> soft refresh video pos=" +
                            std::to_string(ad_pos));
                // ★ 2026-12-13「广告有时候播放两遍」：旧实现这里
                //   RebuildRendererAt(force) 会 Close+Open 新连接；很多
                //   HLS 源每次新连接都会重新插播一段 pre-roll 广告，于是
                //   正片前又看一遍同一段广告。广告结束不能再重开会话，
                //   改为轻量刷新渲染器：Pause+Play 让 MF 重新提交当前帧，
                //   隐藏/显示渲染子窗口 + 重绘，强制换掉残留的广告画面。
                //   若这样仍偶发画面冻结，再走用户手动暂停/拖动或缓冲
                //   超时兜底，绝不为了换帧把广告重播一遍。
                if (st->backend) {
                    st->backend->Pause();
                    st->backend->Play();
                }
                if (st->video_host) {
                    ShowWindow(st->video_host, SW_HIDE);
                    ShowWindow(st->video_host, SW_SHOW);
                    InvalidateRect(st->video_host, nullptr, TRUE);
                }
                InvalidateRect(st->hwnd, nullptr, FALSE);
                return;
            }
        }
    }
    st->last_backend_pos = raw_now;
    st->play_clock_tick = now;
    // ★ 2026-12-10：持续记录「最后一次真实播放位置」作为自动换源续播基准。
    //   错误/重建可能把 play_clock_base 重新锚定甚至清零，换源那一刻再读
    //   即时位置并不可靠（真机换源后 pending=0 / pos=0，从头播放）。
    if (st->got_ready && st->playing && !st->user_paused &&
        st->play_clock_base > 3.0)
        st->resume_pos = st->play_clock_base;
}

void SetPlayingNow(PlayerState* st, bool play) {
    if (!st) return;
    if (st->web_mode) {
        if (st->web_host) st->web_host->SetPaused(!play);
        st->web_state.playing = play;
        st->playing = play;
    } else if (st->backend) {
        if (play) {
            st->backend->Play();
            // 从暂停恢复：重新开始计「缓冲超时」，否则暂停期间攒下的旧
            // buffering_tick 会立刻触发一次超时恢复（等于一恢复就重建）。
            if (st->buffering) st->buffering_tick = GetTickCount();
            st->ahead_empty_ticks = 0;
        } else {
            AdvancePlayClock(st);   // 冻结前把位置推进到当前时刻
            st->backend->Pause();
            // 暂停时清掉缓冲态：MF 在没人读流时会发 WAITING，别把它当成
            // 「卡住」画浮层，也别留一个过期的计时器。
            st->buffering = false;
            st->buffering_tick = 0;
        }
        st->play_clock_tick = GetTickCount();
    }
    // 暂停 / 继续的唯一用户入口都走这里（播放键、空格、点画面中间）。
    st->user_paused = !play;
}

bool IsMutedNow(const PlayerState* st) {
    if (!st) return false;
    if (st->web_mode) return st->web_muted;
    return st->backend && st->backend->IsMuted();
}

void SetVolumeNow(PlayerState* st, double volume) {
    if (!st) return;
    st->volume = volume;
    if (st->web_mode) {
        st->web_muted = false;
        if (st->web_host) {
            st->web_host->SetMuted(false);
            st->web_host->SetVolume(volume);
        }
    } else if (st->backend) {
        st->backend->SetMuted(false);
        st->backend->SetVolume(volume);
    }
}

void ToggleMuteNow(PlayerState* st) {
    if (!st) return;
    if (st->web_mode) {
        st->web_muted = !st->web_muted;
        if (st->web_host) st->web_host->SetMuted(st->web_muted);
    } else if (st->backend) {
        st->backend->SetMuted(!st->backend->IsMuted());
    }
}

// Win11 会给 WS_POPUP 无边框窗口自动加圆角/阴影，看起来仍像「有边框的窗口」。
// 属性 33 = DWMWA_WINDOW_CORNER_PREFERENCE，1 = DWMWCP_DONOTROUND。
// 老系统不支持时返回失败，忽略即可。
void DisableWindowCorners(HWND hwnd) {
    if (!hwnd) return;
    int dont_round = 1;
    DwmSetWindowAttribute(hwnd, 33, &dont_round, sizeof(dont_round));
}

void UpdateDragPos(PlayerState* st, const POINT& p, bool allow_seek) {
    const int span = static_cast<int>(st->progress.right - st->progress.left);
    if (span <= 0) return;
    double ratio = static_cast<double>(p.x - st->progress.left) / span;
    ratio = std::max(0.0, std::min(1.0, ratio));
    st->drag_ratio = ratio;
    const double dur = EffectiveDuration(st);
    // 时长未知（NaN/0）：只更新 UI 预览，不换算成秒，抬起时也不会 Seek。
    st->drag_pos = dur > 0.0 ? ratio * dur : 0.0;
    // 拖动过程中节流 Seek：只松手才跳转时，用户会觉得“拖不动”。120ms
    // 一次既能跟手，又不会把解码器/代理流打爆。
    // ★ 以前按下/松开各调用 2 次 Seek（UpdateDragPos 里一次 + 外层又一次），
    //   日志里一次点击出现 3~4 条 SEEK，互相打架；现在由 allow_seek 统一控制。
    // ★ 需要「重开会话」的代理流拖动时只更新预览（allow_seek=false），
    //   否则每 120ms 重建一次 MF 会话会卡死；终跳在 WM_LBUTTONUP 做一次。
    // seek_unsupported 只作诊断，不再阻止拖动（重启方案已能处理无 Range 流）。
    if (allow_seek && dur > 0.0 && std::isfinite(st->drag_pos)) {
        const DWORD now = GetTickCount();
        if (now - st->last_drag_seek >= 120) {
            st->last_drag_seek = now;
            SeekTo(st, std::min(st->drag_pos, dur));
        }
    }
    if (st->footer.right > st->footer.left)
        InvalidateRect(st->hwnd, &st->footer, FALSE);
}

void UpdateVolume(PlayerState* st, const POINT& p) {
    const int span = static_cast<int>(st->vol_slider.right - st->vol_slider.left);
    if (span <= 0) return;
    double ratio = static_cast<double>(p.x - st->vol_slider.left) / span;
    ratio = std::max(0.0, std::min(1.0, ratio));
    SetVolumeNow(st, ratio);
    if (st->footer.right > st->footer.left)
        InvalidateRect(st->hwnd, &st->footer, FALSE);
}

// -------------------------------------------------------------------- 绘制

// GDI+ 抗锯齿填充（圆钮 / 手柄 / 三角形）。GDI 的 Ellipse/Polygon 无抗锯齿，
// 深色控制栏上的圆形按钮边缘锯齿明显（用户反馈）。GDI+ 已被封面解码使用，
// 同样采用「进程内一次性 Startup、不 Shutdown」的模式。
void EnsureGdiplus() {
    static ULONG_PTR token = 0;
    static bool started = false;
    if (!started) {
        Gdiplus::GdiplusStartupInput input;
        if (Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok)
            started = true;
    }
}

void FillEllipseAA(HDC dc, const RECT& r, COLORREF color) {
    EnsureGdiplus();
    if (!r.right || !r.bottom) return;
    // ★ 全屏控制条 overlay 靠 SetWindowOrgEx 把 footer 坐标平移到 (0,0)。
    //   GDI+ 对 DC 窗口原点的处理不确定（有时认有时不认），所以这里把原点
    //   显式归零、按差值偏移绘制，再恢复——两种行为下结果都一致。否则圆角
    //   播放键会落到 58px 高的浮层之外，表现正是「全屏有进度条但没有播放键」。
    POINT origin{};
    SetWindowOrgEx(dc, 0, 0, &origin);
    {
        Gdiplus::Graphics g(dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::SolidBrush brush(Gdiplus::Color(
            255, GetRValue(color), GetGValue(color), GetBValue(color)));
        g.FillEllipse(&brush,
                      Gdiplus::REAL(r.left - origin.x),
                      Gdiplus::REAL(r.top - origin.y),
                      Gdiplus::REAL(r.right - r.left - 1),
                      Gdiplus::REAL(r.bottom - r.top - 1));
    }
    if (origin.x || origin.y) SetWindowOrgEx(dc, origin.x, origin.y, nullptr);
}

void FillPolygonAA(HDC dc, const POINT* pts, int count, COLORREF color) {
    EnsureGdiplus();
    POINT origin{};
    SetWindowOrgEx(dc, 0, 0, &origin);
    {
        Gdiplus::Graphics g(dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::SolidBrush brush(Gdiplus::Color(
            255, GetRValue(color), GetGValue(color), GetBValue(color)));
        std::vector<Gdiplus::PointF> ptsf;
        for (int i = 0; i < count; ++i)
            ptsf.emplace_back(Gdiplus::REAL(pts[i].x - origin.x),
                              Gdiplus::REAL(pts[i].y - origin.y));
        g.FillPolygon(&brush, ptsf.data(), count);
    }
    if (origin.x || origin.y) SetWindowOrgEx(dc, origin.x, origin.y, nullptr);
}

void PaintGlyphPlay(HDC dc, const RECT& r) {
    const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    const POINT tri[3] = {{cx - 5, cy - 10}, {cx - 5, cy + 10}, {cx + 10, cy}};
    FillPolygonAA(dc, tri, 3, kVidText);
}

// 播放中显示的「停止」图标：正中一个正方形。
// 旧实现按固定偏移画两根 7px 竖条，圆形按钮只有 38px 时两根竖条正好贴在一起，
// 看起来是一个 14×20 的长方块（用户反馈「中间方块不是正方形」）。这里改成
// 以按钮中心为基准的对称正方形，任何尺寸下都保持 1:1。
void PaintGlyphPause(HDC dc, const RECT& r) {
    const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    const int half = std::max<int>(4, std::min(r.right - r.left, r.bottom - r.top) / 5);
    RECT sq = {cx - half, cy - half, cx + half, cy + half};
    const HBRUSH brush = CreateSolidBrush(kVidText);
    FillRect(dc, &sq, brush);
    DeleteObject(brush);
}

void PaintBar(HDC dc, int x, int y, int w, int h, COLORREF color) {
    if (w <= 0 || h <= 0) return;
    RECT r{x, y, x + w, y + h};
    const HBRUSH brush = CreateSolidBrush(color);
    FillRect(dc, &r, brush);
    DeleteObject(brush);
}

// 全屏图标：四角外扩的四条边角。纯 GDI 短条，不依赖字体里是否有 ⛶ 之类的
// 符号（中文字体经常缺字，按钮会变成空白），任何皮肤下都能看清。
void PaintGlyphFullscreen(HDC dc, const RECT& r, COLORREF color) {
    const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    const int hw = 8, hh = 6, len = 5, th = 2;
    PaintBar(dc, cx - hw, cy - hh, len, th, color);
    PaintBar(dc, cx - hw, cy - hh, th, len, color);
    PaintBar(dc, cx + hw - len, cy - hh, len, th, color);
    PaintBar(dc, cx + hw - th, cy - hh, th, len, color);
    PaintBar(dc, cx - hw, cy + hh - th, len, th, color);
    PaintBar(dc, cx - hw, cy + hh - len, th, len, color);
    PaintBar(dc, cx + hw - len, cy + hh - th, len, th, color);
    PaintBar(dc, cx + hw - th, cy + hh - len, th, len, color);
}

// 还原图标：一个空心小方框（窗口化）。
void PaintGlyphRestore(HDC dc, const RECT& r, COLORREF color) {
    const int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    const int w = 14, h = 10, th = 2;
    PaintBar(dc, cx - w / 2, cy - h / 2, w, th, color);
    PaintBar(dc, cx - w / 2, cy + h / 2 - th, w, th, color);
    PaintBar(dc, cx - w / 2, cy - h / 2, th, h, color);
    PaintBar(dc, cx + w / 2 - th, cy - h / 2, th, h, color);
}

std::wstring FormatTime(double s) {
    // NaN / Inf（时长未知）直接给 --:--；否则 static_cast<int>(NaN) 会变成
    // INT_MIN，%02d 打出来就是 "-14:-8"（用户截图）。
    if (!std::isfinite(s) || s < 0.0) return L"--:--";
    const int t = static_cast<int>(std::min(s, 86399.0));
    const int hh = t / 3600, mm = (t % 3600) / 60, ss = t % 60;
    wchar_t buf[32];
    if (hh > 0) swprintf_s(buf, 32, L"%d:%02d:%02d", hh, mm, ss);
    else swprintf_s(buf, 32, L"%02d:%02d", mm, ss);
    return buf;
}

// 皮肤异形 region 的唯一入口：全屏必清、非全屏按当前布局重贴。
// 以前 SetWindowRgn(nullptr) 在 3 处、ApplyWindowRegion 在 3 处各写一遍，
// SetWindowPos 同步投递的 WM_SIZE 与函数末尾的兜底互相穿插，region 可能被
// 重新贴回全屏窗口 → 全屏四角仍带皮肤边框。现在统一到这一个函数。
void ApplyWindowRegionForState(PlayerState* st) {
    if (!st || !st->hwnd || !st->skinned) return;
    if (st->window_fullscreen) {
        SetWindowRgn(st->hwnd, nullptr, TRUE);
        return;
    }
    RECT c{};
    GetClientRect(st->hwnd, &c);
    frame::ApplyWindowRegion(st->hwnd, *st->browser_skin, st->skin_layout, c,
                             st->skin_transparent,
                             ui::ResolveScaleForWindow(st->hwnd));
}

// 切换全屏：真全屏（WS_POPUP、无皮肤/系统边框、无 DWM 圆角、覆盖显示器）。
// 自绘控制条常驻底部，全屏下依旧可以拖动进度（旧版 3 秒自动隐藏会让
// HitTestId 返回 0，进度条点不中）。
// 全屏静止时隐藏鼠标光标（ShowCursor 是全局引用计数，必须成对调用）。
// 仅在显示/隐藏状态翻转时调用，避免多次进出全屏造成计数失衡。
void SetCursorHidden(PlayerState* st, bool hidden) {
    if (!st || st->cursor_visible == !hidden) return;
    st->cursor_visible = !hidden;
    ShowCursor(hidden ? FALSE : TRUE);
}

void ToggleFullscreen(PlayerState* st) {
    if (!st || !st->hwnd) return;
    st->window_fullscreen = !st->window_fullscreen;
    st->last_input = GetTickCount();
    st->hover_id = 0;
    st->pressed_id = 0;
    st->dragging_progress = false;
    st->dragging_volume = false;
    if (GetCapture() == st->hwnd) ReleaseCapture();
    st->controls_hidden = false;
    DisableWindowCorners(st->hwnd);
    if (st->window_fullscreen) {
        RECT cur{};
        GetWindowRect(st->hwnd, &cur);
        // ★ 进入全屏前若窗口已是「假全屏」（rect=整屏，典型是被污染的启动
        //   态：窗口贴满屏幕导致边框在屏幕外、拖不动），别把这个 rect 存成
        //   还原目标——退出全屏会还原回整屏矩形（用户反馈「无法修改尺寸」）。
        //   保留创建时的 saved_rect，样式仍照常保存（进入前必是正常样式）。
        if (!IsMonitorFullscreenRect(cur)) st->saved_rect = cur;
        st->saved_style = GetWindowLongPtrW(st->hwnd, GWL_STYLE);
        // 丢掉 WS_THICKFRAME / WS_CAPTION 等一切会产生系统边框的样式位。
        SetWindowLongPtrW(st->hwnd, GWL_STYLE,
                          WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN);
        HMONITOR mon = MonitorFromWindow(st->hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi))
            SetWindowPos(st->hwnd, HWND_TOPMOST, mi.rcMonitor.left,
                         mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left,
                         mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        // 进入全屏立即隐藏鼠标；WM_TIMER 检测到真实移动后再显示。
        SetCursorHidden(st, true);
    } else {
        SetWindowLongPtrW(st->hwnd, GWL_STYLE, st->saved_style);
        SetWindowPos(st->hwnd, HWND_NOTOPMOST, st->saved_rect.left,
                     st->saved_rect.top,
                     st->saved_rect.right - st->saved_rect.left,
                     st->saved_rect.bottom - st->saved_rect.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        // 退出全屏恢复鼠标光标。
        SetCursorHidden(st, false);
    }
    if (st->backend) st->backend->SetFullscreen(st->window_fullscreen);
    LayoutPlayer(st);
    ApplyWindowRegionForState(st);
    {
        RECT cc{};
        GetClientRect(st->hwnd, &cc);
        RECT wr{};
        GetWindowRect(st->hwnd, &wr);
        char t[260];
        std::snprintf(t, sizeof(t),
                      "FULLSCREEN on=%d style=0x%08llX client=(%ld,%ld) "
                      "window=(%ld,%ld,%ld,%ld)",
                      st->window_fullscreen ? 1 : 0,
                      static_cast<unsigned long long>(
                          GetWindowLongPtrW(st->hwnd, GWL_STYLE)),
                      cc.right, cc.bottom, wr.left, wr.top, wr.right, wr.bottom);
        AppendUiLog(t);
    }
    InvalidateRect(st->hwnd, nullptr, FALSE);
}

} // namespace

// URL 工具函数定义在文件后段，但下面的错误处理要用到。
// ⚠ 这两个声明必须放在匿名 namespace **之外**：放进匿名 namespace 会多出一个
// 内部链接的同名函数，与后面 ttplayer::video 里的定义构成重载歧义
// （error C2668 对重载函数的调用不明确）。
bool LooksPlayableMediaUrl(const std::wstring& url);
bool LooksLikeHlsUrl(const std::wstring& url);

// 打开指定线路 / 启动 HLS 拼接回退：定义在文件后段，但 WndProc 里要用
// （WM_USER+4 报错回退、WM_USER+7 解析成功后重开、WM_USER+8 直连超时回退）。
void OpenSourceAt(PlayerState* st, int index);
void StartHlsConcat(PlayerState* st, const VideoPlayerSource& src);
void CloseProtocolSession(PlayerState* st);

// 切到下一条线路并重新打开（定义在 ShowVideoPlayer 附近）。
void SwitchSource(PlayerState* st);
// 控制栏「切换源」弹出全部线路名供选择（定义在 ShowVideoPlayer 附近）。
void ShowSourceMenu(PlayerState* st);
// 控制栏「选集」弹出剧集列表（定义在 ShowVideoPlayer 附近）。
void ShowEpisodePanel(PlayerState* st);

namespace {

// 网页兜底：当前线路是 http(s) 网页（不是直链媒体）且解析全部失败时，
// 用 exe 注入的 WebView2 工厂在画面区加载该网页播放。
// 返回 true 表示已接管显示（调用方不要再画「播放失败」浮层）。
bool TryStartWebFallback(PlayerState* st) {
    if (!st) return false;
    if (st->web_mode && st->web_host) {  // 已在网页模式：保持
        st->error_text.clear();
        return true;
    }
    const VideoWebHostFactory factory = GetVideoWebHostFactory();
    if (!factory) return false;  // exe 未注入（例如旧宿主）：保持原有失败提示
    if (st->source_index < 0 ||
        st->source_index >= static_cast<int>(st->sources.size()))
        return false;
    const std::wstring& url = st->sources[st->source_index].url;
    if (url.rfind(L"http://", 0) != 0 && url.rfind(L"https://", 0) != 0)
        return false;
    if (LooksPlayableMediaUrl(url)) return false;  // 直链媒体不交给网页
    if (IsCloudShareUrl(core::WideToUtf8(url))) {
        // 网盘分享页：不打开网页兜底（否则用户被丢到登录页）。明确提示，
        // 让用户切其它线路 / 其它源。
        st->error_text = L"该线路是网盘分享页（需登录网盘），已跳过。请切换其它线路或片源";
        return false;
    }
    if (ttplayer::video::LooksLikeJsonApiUrl(core::WideToUtf8(url))) {
        // 数据接口（返回 JSON）：打开网页兜底只会把整屏 JSON 文本糊在画面上
        // （用户截图就是这个）。宁可提示，也不要显示一屏接口数据。
        st->error_text =
            L"该线路是数据接口（返回 JSON），不是网页播放页，已跳过。\n\n"
            L"请点标题栏「切换源」换一条线路，或换一个片源。";
        return false;
    }
    {
        // 豆瓣资料页（豆瓣片单源给的 sharing_url / subject 页 / doubanapp
        // dispatch）：不是播放页，弹出来也没有播放器（用户明确反馈「这种的
        // 不能要」）。桥层已优先剔除并跨源找直链，这里是兜底。
        const std::string url8 = core::WideToUtf8(url);
        std::string lower;
        lower.reserve(url8.size());
        for (unsigned char c : url8)
            lower.push_back(static_cast<char>(tolower(c)));
        if (lower.find("douban.com") != std::string::npos ||
            lower.find("doubanapp.com") != std::string::npos) {
            st->error_text =
                L"该线路是豆瓣资料页（只是介绍页，不是播放页），已跳过。\n\n"
                L"请点标题栏「切换源」换其它线路，或换一个片源。";
            AppendPlayFailLog(
                "类型: 拒绝豆瓣资料页兜底\n影片/集名: " +
                core::WideToUtf8(st->title_text) + "\n当前线路: " +
                core::WideToUtf8(st->line_label) + "\n当前地址: " + url8 +
                "\n");
            return false;
        }
    }

    st->web_host.reset();
    // ★ 需求变更：web 形态下自绘控制条**照常显示**（站点控件由注入脚本隐藏）。
    //   WebView2 只占画面区，底部控制栏属于父窗，点击不会被吞。
    st->web_mode = true;
    st->web_state = VideoWebState{};
    st->web_muted = false;
    AppendUiLog("MODE web=1 native-controls=1 url=" +
                RedactUrl(core::WideToUtf8(url)).substr(0, 160));
    LayoutPlayer(st);
    // 先按 0×0 创建：页面照常执行 JS/发请求，但不闪网页；嗅探命中会切原生。
    RECT hidden{};
    st->web_host = factory(st->hwnd, hidden, url);
    if (!st->web_host) {
        st->web_mode = false;
        LayoutPlayer(st);
        return false;
    }
    st->web_resolve_hidden = true;
    st->web_resolve_deadline = GetTickCount() + 7000;
    {
        const HWND host = st->hwnd;
        // 页面播放器点全屏 → 宿主播放窗进入真全屏（否则只是窗口内最大化）。
        st->web_host->SetFullscreenCallback([host](bool on) {
            PostMessageW(host, WM_USER + 12, on ? 1 : 0, 0);
        });
        // <video> 状态回推：只投递消息，不在 COM 回调里直接改 PlayerState
        //（窗口销毁时在途回调会踩已释放对象）。
        st->web_host->SetStateCallback(
            [host](const VideoWebState& s) {
                if (!::IsWindow(host)) return;
                auto* copy = new VideoWebState(s);
                if (!::PostMessageW(host, WM_USER + 14, 0,
                                    reinterpret_cast<LPARAM>(copy)))
                    delete copy;
            });
        // 直链嗅探：网页自己算出 m3u8 后自动切回原生播放（Bttwoo 这类站的
        // 地址由页面 WASM 现算，HTTP 层拿不到）。
        st->web_host->SetMediaSniffCallback(
            [host](const std::string& media) {
                if (!::IsWindow(host) || media.empty()) return;
                auto* copy = new std::string(media);
                if (!::PostMessageW(host, WM_USER + 15, 0,
                                    reinterpret_cast<LPARAM>(copy)))
                    delete copy;
            });
        // 通用网页形态：页面顶层框架回推鼠标事件（TTPEV:mouse:...），宿主按
        // 同一套自绘控制条逻辑处理单击暂停 / 双击全屏 / 控制条按钮。
        st->web_host->SetEventCallback([host](const std::string& ev) {
            if (!::IsWindow(host)) return;
            char* copy = _strdup(ev.c_str());
            if (!copy) return;
            if (!::PostMessageW(host, WM_USER + 60, 0,
                                reinterpret_cast<LPARAM>(copy)))
                free(copy);
        });
    }
    st->error_text.clear();
    // WebView2 接管画面后没有 MF 的 on_ready 回调：不清这些标志会让
    // WM_TIMER 一直按「中央浮层」整窗重绘（且 web 页上层浮层无意义）。
    st->got_ready = true;
    st->resolving = false;
    st->hls_running = false;
    st->download_running = false;
    if (st->video_host) ShowWindow(st->video_host, SW_HIDE);
    AppendPlayFailLog("类型: 已回退网页内嵌播放（WebView2）\n影片/集名: " +
                      core::WideToUtf8(st->title_text) + "\n当前线路: " +
                      core::WideToUtf8(st->line_label) + "\n当前地址: " +
                      core::WideToUtf8(url) + "\n");
    return true;
}

}  // namespace

void PaintFooterControls(PlayerState* st, HDC dc) {
    if (!st) return;
    if (ControlsHidden(st)) return;
    if (st->footer.bottom <= st->footer.top) return;
    // 整窗已双缓冲，这里直接画进后台位图即可（不再嵌套一层）。
    theme::FillSolidRect(dc, st->footer, kVidBar);
    theme::FillSolidRect(dc, {st->footer.left, st->footer.top,
                              st->footer.right, st->footer.top + 1},
                         kVidBarLine);
    // 圆形播放键
    {
        const bool hot = st->hover_id == 2;
        FillEllipseAA(dc, st->play_btn,
                      hot ? kVidAccentHot : kVidAccent);
        if (IsPlayingNow(st)) PaintGlyphPause(dc, st->play_btn);
        else PaintGlyphPlay(dc, st->play_btn);
    }
    // 进度条：轨道 + 缓冲段 + 已播填充 + 圆形滑块。
    const double dur = EffectiveDuration(st);
    const double pos = st->dragging_progress
                           ? (dur > 0.0 ? st->drag_pos : CurrentPosition(st))
                           : CurrentPosition(st);
    double ratio = dur > 0.0 ? std::min(1.0, std::max(0.0, pos / dur)) : 0.0;
    if (dur <= 0.0 && st->dragging_progress) ratio = st->drag_ratio;
    theme::DrawRoundedBox(dc, st->progress, kVidTrack, CLR_INVALID, 3);
    int thumb_x = st->progress.left;
    const int span = st->progress.right - st->progress.left;
    if (span > 0) {
        // 已缓冲段（浅色，位于已播填充之后）：预加载的缓冲进度（用户需求）。
        // 缓冲可能只有几十秒，在 1.5 小时的片子上按比例不足 1px —— 给一个
        // 最小可见宽度，保证用户总能在进度条里看到「缓冲到哪」。
        const int fill_w = static_cast<int>(span * ratio);
        if (dur > 0.0 && st->buffer_end_sec > pos + 0.5) {
            const double buffered_ratio = std::min(
                1.0, std::max(0.0, st->buffer_end_sec / dur));
            const int buf_w = std::min(
                span, std::max(static_cast<int>(span * buffered_ratio),
                               fill_w + kMinBufferedPx));
            if (buf_w > fill_w) {
                RECT buf = st->progress;
                buf.left = st->progress.left + fill_w;
                buf.right = st->progress.left + buf_w;
                theme::DrawRoundedBox(dc, buf, kVidBuffered, CLR_INVALID, 3);
            }
        }
        if (dur > 0.0 && fill_w > 0) {
            RECT fill = st->progress;
            fill.right = fill.left + fill_w;
            theme::DrawRoundedBox(dc, fill, kVidAccent, CLR_INVALID, 3);
        }
        thumb_x = st->progress.left + fill_w;
    }
    const int cy = (st->footer.top + st->footer.bottom) / 2;
    {
        const int r = (st->hover_id == 5 || st->dragging_progress) ? 8 : 6;
        FillEllipseAA(dc, {thumb_x - r, cy - r, thumb_x + r, cy + r},
                      kVidText);
    }
    // 时间：时长未知显示 --:--
    std::wstring t = FormatTime(pos) + L" / " +
                     (dur > 0.0 ? FormatTime(dur) : L"--:--");
    theme::DrawTextIn(dc, st->time_text, t.c_str(), kVidDim,
                      PlayerSmallFont(), theme::kCenterFormat);
    // 音量按钮 + 滑条
    const bool muted = IsMutedNow(st);
    if (st->hover_id == 3)
        theme::DrawRoundedBox(dc, st->vol_btn, kVidHot, CLR_INVALID, 4);
    theme::DrawTextIn(dc, st->vol_btn, muted ? L"静音" : L"音量",
                      muted ? kVidError
                            : (st->hover_id == 3 ? kVidText : kVidDim),
                      PlayerSmallFont(), theme::kCenterFormat);
    theme::DrawRoundedBox(dc, st->vol_slider, kVidTrack, CLR_INVALID, 3);
    {
        const double vol = !muted ? st->volume : 0.0;
        RECT fill = st->vol_slider;
        fill.right = fill.left + static_cast<LONG>(
            (fill.right - fill.left) * std::min(1.0, vol));
        if (fill.right > fill.left)
            theme::DrawRoundedBox(dc, fill, kVidAccent, CLR_INVALID, 3);
        const int vx = std::max(fill.right, st->vol_slider.left);
        FillEllipseAA(dc, {vx - 6, cy - 6, vx + 6, cy + 6}, kVidText);
    }
    // 选集（剧集才有）
    if (st->episodes.size() > 1 &&
        st->episode_btn.right > st->episode_btn.left) {
        const bool hot = st->hover_id == 8;
        theme::DrawRoundedBox(dc, st->episode_btn,
                              hot ? kVidAccentHot : kVidHot,
                              kVidBarLine, 4);
        std::wstring label = L"选集";
        for (const auto& ep : st->episodes) {
            if (st->source_index >= 0 &&
                st->source_index < static_cast<int>(st->sources.size()) &&
                ep.url == st->sources[st->source_index].url &&
                !ep.title.empty()) {
                label = ep.title;
                break;
            }
        }
        if (label.size() > 8) label = label.substr(0, 7) + L"…";
        theme::DrawTextIn(dc, st->episode_btn, label.c_str(),
                          kVidText, PlayerSmallFont(),
                          theme::kCenterFormat);
    }
    // 切换源
    if (st->sources.size() > 1 &&
        st->source_btn.right > st->source_btn.left) {
        const bool hot = st->hover_id == 7;
        theme::DrawRoundedBox(dc, st->source_btn,
                              hot ? kVidAccentHot : kVidHot,
                              kVidBarLine, 4);
        std::wstring label = L"切换源";
        if (st->source_index >= 0 &&
            st->source_index < static_cast<int>(st->sources.size()) &&
            !st->sources[st->source_index].name.empty())
            label = st->sources[st->source_index].name;
        if (label.size() > 10) label = label.substr(0, 9) + L"…";
        theme::DrawTextIn(dc, st->source_btn, label.c_str(),
                          kVidText, PlayerSmallFont(),
                          theme::kCenterFormat);
    }
    // 全屏 / 还原按钮
    theme::DrawRoundedBox(dc, st->fs_btn,
                          st->hover_id == 4 ? kVidAccentHot : kVidHot,
                          kVidBarLine, 4);
    if (st->window_fullscreen)
        PaintGlyphRestore(dc, st->fs_btn, kVidText);
    else
        PaintGlyphFullscreen(dc, st->fs_btn, kVidText);
}

// ── 中央浮层绘制（抽离自 WM_PAINT）：错误 / 切换线路 / 缓冲 / 加载动画。
//    client 为调用方矩形（原点 0,0）。父窗不再直接画——出画面后 video_host
//    可见时父窗画的浮层会被它盖住（全屏更甚），一律经 center overlay 显示。
void PaintCenterOverlay(PlayerState* st, HDC dc, const RECT& client) {
    if (!st) return;
    const int cx = (client.right - client.left) / 2;
    const int cym = (client.bottom - client.top) / 2;
    if (!st->error_text.empty() && !st->web_mode) {
        const RECT box = {cx - 190, cym - 46, cx + 190, cym + 46};
        theme::DrawRoundedBox(dc, box, RGB(30, 22, 24), kVidError, 8);
        theme::DrawTextIn(dc, {box.left + 14, box.top + 8, box.right - 14,
                               box.top + 30},
                          L"播放失败", kVidError, PlayerSmallFont(),
                          theme::kCenterFormat);
        theme::DrawTextIn(dc, {box.left + 14, box.top + 32, box.right - 14,
                               box.bottom - 8},
                          st->error_text.c_str(), kVidDim,
                          PlayerSmallFont(),
                          DT_CENTER | DT_WORDBREAK | DT_NOPREFIX |
                              DT_END_ELLIPSIS);
    } else if (st->switching_hint) {
        const int dots = static_cast<int>((GetTickCount() / 400) % 4);
        theme::DrawTextIn(dc, {cx - 170, cym - 16, cx + 170, cym + 16},
                          (L"正在切换线路…" + std::wstring(dots, L'.'))
                              .c_str(),
                          kVidDim, PlayerSmallFont(),
                          theme::kCenterFormat);
    } else if (st->buffering) {
        const int dots = static_cast<int>((GetTickCount() / 400) % 4);
        std::wstring text;
        if (st->buffer_percent >= 0)
            text = L"正在缓冲 " + std::to_wstring(st->buffer_percent) +
                   L"%" + std::wstring(dots, L'…');
        else
            text = L"正在缓冲" + std::wstring(dots, L'…');
        theme::DrawTextIn(dc, {cx - 150, cym - 16, cx + 150, cym + 16},
                          text.c_str(),
                          kVidDim, PlayerSmallFont(),
                          theme::kCenterFormat);
        if (st->buffer_percent >= 0) {
            const RECT bar{cx - 120, cym + 24, cx + 120, cym + 32};
            theme::DrawRoundedBox(dc, bar, RGB(40, 40, 44), kVidDim, 4);
            const int fill = (bar.right - bar.left) *
                             st->buffer_percent / 100;
            if (fill > 0) {
                RECT done{bar.left, bar.top, bar.left + fill,
                          bar.bottom};
                theme::DrawRoundedBox(dc, done, RGB(90, 160, 255),
                                      kVidDim, 4);
            }
        }
    } else if (st->hls_running) {
        const int pct = st->hls_percent.load();
        theme::DrawTextIn(dc, {cx - 150, cym - 16, cx + 150, cym + 16},
                          (L"正在缓冲 " + std::to_wstring(pct) +
                           L"%").c_str(),
                          kVidDim, PlayerSmallFont(),
                          theme::kCenterFormat);
    } else if (st->download_running) {
        theme::DrawTextIn(dc, {cx - 150, cym - 16, cx + 150, cym + 16},
                          L"正在准备播放…", kVidDim, PlayerSmallFont(),
                          theme::kCenterFormat);
    } else if (st->resolving) {
        theme::DrawTextIn(dc, {cx - 170, cym - 16, cx + 170, cym + 16},
                          L"正在解析播放地址…", kVidDim, PlayerSmallFont(),
                          theme::kCenterFormat);
    } else if (!st->got_ready) {
        const int dots = static_cast<int>((GetTickCount() / 400) % 4);
        const std::wstring text = L"正在加载" + std::wstring(dots, L'·');
        theme::DrawTextIn(dc, {cx - 120, cym - 16, cx + 120, cym + 16},
                          text.c_str(), kVidDim, PlayerSmallFont(),
                          theme::kCenterFormat);
    }
}

// ── 全屏控制条 overlay：浮在 video_host 之上的兄弟子窗口 ─────────────────
// 鼠标消息全部转发父窗（坐标换算回父窗 client），命中/拖动/唤出逻辑复用
// 父窗 WM_LBUTTONDOWN 等现成代码；自身 250ms 刷新以跟进 hover/进度。
constexpr wchar_t kFooterOverlayClass[] = L"TTVideoFooterOverlay";

LRESULT CALLBACK FooterOverlayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<PlayerState*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                              reinterpret_cast<LPARAM>(cs->lpCreateParams));
            return TRUE;
        }
        case WM_ERASEBKGND:
            return 1;   // 自绘，背景由 WM_PAINT 覆盖
        case WM_PAINT: {
            if (!st) return DefWindowProcW(hwnd, msg, wp, lp);
            PAINTSTRUCT ps{};
            HDC screen = BeginPaint(hwnd, &ps);
            RECT c{};
            GetClientRect(hwnd, &c);
            const int cw = c.right, ch = c.bottom;
            HDC dc = screen;
            HBITMAP back_bmp = nullptr;
            HGDIOBJ back_old = nullptr;
            HDC back_dc = nullptr;
            if (cw > 0 && ch > 0) {
                back_dc = CreateCompatibleDC(screen);
                if (back_dc) {
                    back_bmp = CreateCompatibleBitmap(screen, cw, ch);
                    if (back_bmp) {
                        back_old = SelectObject(back_dc, back_bmp);
                        dc = back_dc;
                    } else {
                        DeleteDC(back_dc);
                        back_dc = nullptr;
                    }
                }
            }
            // 坐标平移：PaintFooterControls 用父窗坐标（footer.top≈窗口高-58），
            // overlay 本身只有 58px 高——不设 DC 原点就全画到窗口外（全屏
            // 暂停/移鼠标不显示进度条的根因）。逻辑(footer.left,footer.top)
            // → 物理(0,0)，绘制即落在 overlay 内。
            if (st->footer_overlay == hwnd)
                SetWindowOrgEx(dc, st->footer.left, st->footer.top, nullptr);
            PaintFooterControls(st, dc);
            if (dc != screen) {
                SetWindowOrgEx(dc, 0, 0, nullptr);   // 复位后再整块拷贝
                BitBlt(screen, 0, 0, cw, ch, dc, 0, 0, SRCCOPY);
                SelectObject(dc, back_old);
                DeleteObject(back_bmp);
                DeleteDC(dc);
            }
            EndPaint(hwnd, &ps);
            if (st && !st->overlay_paint_logged) {
                st->overlay_paint_logged = true;
                char t[200];
                std::snprintf(t, sizeof(t),
                              "OVERLAY paint client=(%ld,%ld) footer=(%ld,%ld,"
                              "%ld,%ld) dc=%s",
                              cw, ch, st->footer.left, st->footer.top,
                              st->footer.right, st->footer.bottom,
                              dc != screen ? "buf" : "screen");
                AppendUiLog(t);
            }
            return 0;
        }        case WM_TIMER:   // 自刷新：hover / 进度 / 时间每 250ms 跟进
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_SETCURSOR:   // 光标形状交给父窗（手型/箭头按命中区）
            if (st) {
                SendMessageW(st->hwnd, WM_SETCURSOR, wp, lp);
                return TRUE;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_MOUSEMOVE: {
            // 转发父窗：坐标从 overlay client 换回父窗 client。
            if (!st || !st->hwnd) return 0;
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            MapWindowPoints(hwnd, st->hwnd, &p, 1);
            SendMessageW(st->hwnd, msg, wp, MAKELPARAM(p.x, p.y));
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool EnsureFooterOverlayClass() {
    static const bool registered = [] {
        WNDCLASSW wc{};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = FooterOverlayProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = nullptr;
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kFooterOverlayClass;
        return RegisterClassW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }();
    return registered;
}

// ── 选集面板：可滚动的列表，替代原来的下拉菜单 ─────────────────────────
// 剧集很多时（真机 102 集、历史最多 400 集），TrackPopupMenu 会超出屏幕
// 或只剩一小条可滚动区域。这里改成覆盖在画面上的子窗口 + 系统 LISTBOX：
// 垂直滚动条天然支持任意集数，面板尺寸按窗口客户区限制，不会越界。
constexpr wchar_t kEpisodePanelClass[] = L"TTVideoEpisodePanel";
constexpr int kEpisodePanelListId = 1;

void SwitchToEpisode(PlayerState* st, std::size_t index);
void HideEpisodePanel(PlayerState* st);

HBRUSH EpisodePanelListBrush() {
    static HBRUSH brush = CreateSolidBrush(RGB(20, 24, 32));
    return brush;
}

// 列表获得焦点后 Esc 消息先到 LISTBOX，不会到面板窗口；子类化转发关闭。
LRESULT CALLBACK EpisodeListSubclassProc(HWND hwnd, UINT msg, WPARAM wp,
                                         LPARAM lp, UINT_PTR id,
                                         DWORD_PTR ref) {
    (void)id;
    auto* st = reinterpret_cast<PlayerState*>(ref);
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        if (st) HideEpisodePanel(st);
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

LRESULT CALLBACK EpisodePanelProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<PlayerState*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                              reinterpret_cast<LPARAM>(cs->lpCreateParams));
            return TRUE;
        }
        case WM_CREATE: {
            if (!st) return -1;
            st->episode_panel = hwnd;
            HWND list = CreateWindowExW(
                0, L"LISTBOX", L"",
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY |
                    LBS_NOINTEGRALHEIGHT | WS_CLIPSIBLINGS | WS_BORDER,
                16, 56, 10, 10, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEpisodePanelListId)),
                GetModuleHandleW(nullptr), nullptr);
            if (!list) return -1;
            st->episode_list = list;
            SendMessageW(list, WM_SETFONT,
                         reinterpret_cast<WPARAM>(PlayerSmallFont()), TRUE);
            SetWindowSubclass(list, EpisodeListSubclassProc, 1,
                              reinterpret_cast<DWORD_PTR>(st));
            return 0;
        }
        case WM_SIZE: {
            if (st && st->episode_list) {
                RECT c{};
                GetClientRect(hwnd, &c);
                MoveWindow(st->episode_list, 16, 56,
                           std::max(10, static_cast<int>(c.right) - 32),
                           std::max(10, static_cast<int>(c.bottom) - 72), TRUE);
            }
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            RECT c{};
            GetClientRect(hwnd, &c);
            HBRUSH bg = CreateSolidBrush(RGB(20, 24, 32));
            FillRect(dc, &c, bg);
            DeleteObject(bg);
            HPEN pen = CreatePen(PS_SOLID, 1, RGB(78, 92, 116));
            HGDIOBJ old_pen = SelectObject(dc, pen);
            HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
            RoundRect(dc, 0, 0, c.right, c.bottom, 10, 10);
            SelectObject(dc, old_brush);
            SelectObject(dc, old_pen);
            DeleteObject(pen);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(238, 242, 250));
            HGDIOBJ old_font = SelectObject(dc, PlayerTitleFont());
            std::wstring title = L"选集（共 " +
                std::to_wstring(st ? st->episode_panel_count : 0) + L" 集）";
            RECT tr{16, 14, c.right - 16, 42};
            DrawTextW(dc, title.c_str(), -1, &tr,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            SelectObject(dc, PlayerSmallFont());
            SetTextColor(dc, RGB(150, 160, 178));
            RECT hr{16, 42, c.right - 16, 56};
            DrawTextW(dc, L"滚轮 / 滚动条浏览 · 点击集数切换 · Esc 关闭", -1,
                      &hr, DT_LEFT | DT_VCENTER | DT_SINGLELINE |
                               DT_END_ELLIPSIS);
            SelectObject(dc, old_font);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLORLISTBOX: {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetTextColor(dc, RGB(232, 236, 244));
            SetBkColor(dc, RGB(20, 24, 32));
            return reinterpret_cast<LRESULT>(EpisodePanelListBrush());
        }
        case WM_COMMAND: {
            if (st && st->episode_panel_open &&
                LOWORD(wp) == kEpisodePanelListId &&
                (HIWORD(wp) == LBN_SELCHANGE || HIWORD(wp) == LBN_DBLCLK)) {
                HWND list = reinterpret_cast<HWND>(lp);
                const int sel = static_cast<int>(
                    SendMessageW(list, LB_GETCURSEL, 0, 0));
                if (sel >= 0) {
                    const LRESULT data =
                        SendMessageW(list, LB_GETITEMDATA, sel, 0);
                    if (data >= 0) {
                        const std::size_t index =
                            static_cast<std::size_t>(data);
                        HideEpisodePanel(st);
                        SwitchToEpisode(st, index);
                    }
                }
                return 0;
            }
            break;
        }
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                HideEpisodePanel(st);
                return 0;
            }
            break;
        case WM_DESTROY:
            if (st) {
                if (st->episode_list && IsWindow(st->episode_list))
                    st->episode_list = nullptr;   // 子窗口由系统一并销毁
                if (st->episode_panel == hwnd) st->episode_panel = nullptr;
                st->episode_panel_open = false;
            }
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool EnsureEpisodePanelClass() {
    static const bool registered = [] {
        WNDCLASSW wc{};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = EpisodePanelProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kEpisodePanelClass;
        return RegisterClassW(&wc) != 0 ||
               GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }();
    return registered;
}

bool EnsureEpisodePanel(PlayerState* st) {
    if (!st || !st->hwnd) return false;
    if (st->episode_panel && IsWindow(st->episode_panel)) return true;
    if (!EnsureEpisodePanelClass()) return false;
    HWND panel = CreateWindowExW(
        0, kEpisodePanelClass, L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 10, 10,
        st->hwnd, nullptr, GetModuleHandleW(nullptr), st);
    if (!panel) return false;
    ShowWindow(panel, SW_HIDE);
    return true;
}

void HideEpisodePanel(PlayerState* st) {
    if (!st || !st->episode_panel) return;
    ShowWindow(st->episode_panel, SW_HIDE);
    st->episode_panel_open = false;
    st->source_menu_open = false;
    HWND focus = GetFocus();
    if (focus && (focus == st->episode_list ||
                  IsChild(st->episode_panel, focus)))
        SetFocus(st->hwnd);
    InvalidateRect(st->hwnd, nullptr, FALSE);
}

int EpisodeCurrentIndex(PlayerState* st) {
    if (!st || st->episodes.empty()) return -1;
    std::wstring playing_url;
    if (st->source_index >= 0 &&
        st->source_index < static_cast<int>(st->sources.size()))
        playing_url = st->sources[static_cast<std::size_t>(st->source_index)].url;
    for (std::size_t i = 0; i < st->episodes.size() && !playing_url.empty();
         ++i) {
        if (st->episodes[i].url == playing_url) return static_cast<int>(i);
        for (const auto& source : st->episodes[i].sources) {
            if (source.url == playing_url) return static_cast<int>(i);
        }
    }
    if (st->current_ep >= 0 &&
        st->current_ep < static_cast<int>(st->episodes.size()))
        return st->current_ep;
    return -1;
}

        

LRESULT CALLBACK VideoPlayerProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    PlayerState* st = reinterpret_cast<PlayerState*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            st = reinterpret_cast<PlayerState*>(cs->lpCreateParams);
            if (st) {
                st->hwnd = hwnd;
                g_player = st;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                                  reinterpret_cast<LONG_PTR>(st));
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        case WM_CREATE: {
            if (!st) return -1;
            // ★ WS_CLIPSIBLINGS 必须加：视频渲染子窗口每帧重绘，若不做兄弟
            //   裁剪，它会把叠在上面的 footer_overlay（全屏控制条）整块刷掉
            //   —— 这正是「全屏看不到进度条/播放按钮」的根因（浮层确实创建、
            //   显示、绘制了，但每一帧都被视频重绘覆盖）。
            st->video_host = CreateWindowW(
                L"STATIC", L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                0, 0, 10, 10, hwnd, nullptr, nullptr, nullptr);
            if (!st->video_host) return -1;
            // 渲染子窗口不吃鼠标：命中测试会跳过被禁用的窗口（连同它内部的
            // MF 渲染子窗），于是画面区的点击 / 双击 / 移动都能落到父窗，
            // 双击画面切全屏、全屏下动鼠标唤出控件才生效。禁用不影响绘制。
            EnableWindow(st->video_host, FALSE);
            // 全屏控制条 overlay（Z 序在 video_host 之后=画在其上）：同样
            // 禁用让鼠标穿透到父窗（复用现有命中逻辑），自身只负责绘制。
            if (EnsureFooterOverlayClass()) {
                st->footer_overlay = CreateWindowExW(
                    0, kFooterOverlayClass, L"",
                    WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 10, 10, hwnd, nullptr,
                    GetModuleHandleW(nullptr), st);
                if (st->footer_overlay) {
                    EnableWindow(st->footer_overlay, FALSE);
                    SetTimer(st->footer_overlay, 1, 250, nullptr);
                    ShowWindow(st->footer_overlay, SW_HIDE);
                    AppendUiLog("OVERLAY create ok");
                } else {
                    AppendUiLog("OVERLAY create FAIL err=" +
                                std::to_string(GetLastError()));
                }
            } else {
                AppendUiLog("OVERLAY class FAIL err=" +
                            std::to_string(GetLastError()));
            }
            // Win11 自动圆角会让无边框 WS_POPUP 看起来仍带一圈边，先关掉。
            DisableWindowCorners(hwnd);
            st->last_input = GetTickCount();
            SetTimer(hwnd, 1, 250, nullptr);
            return 0;
        }
        case WM_USER + 60: {  // 本地 hls.js 页 / 网页页 TTPEV 事件（_strdup UTF-8）
            char* raw = reinterpret_cast<char*>(lp);
            std::string ev = raw ? raw : "";
            if (raw) free(raw);
            if (!st || !st->web_mode) return 0;
            if (ev.rfind("mouse:", 0) == 0) {
                // 页面鼠标事件回推：mouse:<down|up|move>:<fx>:<fy>（fx/fy 为
                // 相对 WebView2 视口 0..1 比例；WebView2 视口 = st->content）。
                // WebView2 子窗口盖在画面上会吞掉父窗的鼠标消息，导致单击暂停
                // / 双击全屏 / 全屏后底部控制条按钮全点不到（用户反馈）。这里
                // 换算成父窗客户区坐标：
                //  · down/up → PostMessage WM_LBUTTONDOWN/UP，复用父窗原有
                //              HitTestId / 双击判定 / pressed_id 逻辑；
                //  · move    → 直接更新 hover / 拖动预览，**不走 WM_MOUSEMOVE**：
                //              那条路径会 TrackMouseEvent(TME_LEAVE)，而光标实际
                //              停在 WebView2 子窗口上，父窗立刻收到 WM_MOUSELEAVE
                //              把刚设的 hover_id 清 0——全屏后底部按钮「hover 没
                //              反应」正是这个原因；
                //  · leave   → 光标移出窗口，清 hover。
                if (ev == "mouse:leave") {
                    if (st->hover_id) {
                        st->hover_id = 0;
                        if (st->footer.bottom > st->footer.top)
                            InvalidateRect(hwnd, &st->footer, FALSE);
                        if (st->title.bottom > st->title.top)
                            InvalidateRect(hwnd, &st->title, FALSE);
                        if (st->footer_overlay &&
                            IsWindowVisible(st->footer_overlay))
                            InvalidateRect(st->footer_overlay, nullptr, FALSE);
                    }
                    return 0;
                }
                char kind[16] = {0};
                double fx = 0.0, fy = 0.0;
                if (std::sscanf(ev.c_str() + 6, "%15[^:]:%lf:%lf", kind, &fx, &fy) == 3) {
                    if (fx < 0.0) fx = 0.0;
                    if (fx > 1.0) fx = 1.0;
                    if (fy < 0.0) fy = 0.0;
                    if (fy > 1.0) fy = 1.0;
                    const RECT& c = st->content;
                    if (c.right > c.left && c.bottom > c.top) {
                        const int x = c.left + static_cast<int>(fx * (c.right - c.left) + 0.5);
                        const int y = c.top + static_cast<int>(fy * (c.bottom - c.top) + 0.5);
                        const LPARAM lp2 = MAKELPARAM(static_cast<short>(x), static_cast<short>(y));
                        if (std::strcmp(kind, "down") == 0) {
                            st->web_mouse_down_pending = true;
                            PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp2);
                        } else if (std::strcmp(kind, "up") == 0) {
                            PostMessageW(hwnd, WM_LBUTTONUP, 0, lp2);
                        } else if (std::strcmp(kind, "move") == 0) {
                            POINT p{x, y};
                            if (st->dragging_progress) {
                                UpdateDragPos(st, p, !NeedsRestartSeek(st));
                            } else if (st->dragging_volume) {
                                UpdateVolume(st, p);
                            } else {
                                const int id = HitTestId(st, p);
                                if (id != st->hover_id) {
                                    st->hover_id = id;
                                    if (st->footer.bottom > st->footer.top)
                                        InvalidateRect(hwnd, &st->footer, FALSE);
                                    if (st->title.bottom > st->title.top)
                                        InvalidateRect(hwnd, &st->title, FALSE);
                                    if (st->footer_overlay &&
                                        IsWindowVisible(st->footer_overlay))
                                        InvalidateRect(st->footer_overlay, nullptr, FALSE);
                                }
                            }
                        }
                    }
                }
                return 0;
            }
            if (!st->hls_web_mode) return 0;
            if (ev != "waiting")
                AppendUiLog("HLSWEB ev " + HlsShort(ev, 140));
            if (ev == "playing") {
                st->buffering = false;
                st->playing = true;
                st->switching_hint = false;
                st->switch_expect_dur = 0.0;
                st->auto_source_tried = 0;
                st->error_retry_count = 0;
                st->source_reload_count = 0;
                st->last_hls_web_fatal = 0;
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (ev == "waiting") {
                if (!st->user_paused) {
                    if (!st->buffering) st->buffering_tick = GetTickCount();
                    st->buffering = true;
                    // 不在这里把 buffer_percent 清成 -1：WM_USER+14 会按页面回推的
                    // buffered_end 持续算「前方已缓冲秒数 → 百分比」。
                    if (st->buffer_percent < 0) st->buffer_percent = 0;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            } else if (ev == "paused") {
                st->buffering = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (ev.rfind("fatal:", 0) == 0) {
                AppendUiLog("HLSWEB fatal " + ev + " pos=" + std::to_string(CurrentPosition(st)));
                std::string cur_u = (st->source_index >= 0 &&
                                     st->source_index < static_cast<int>(st->sources.size()))
                    ? core::WideToUtf8(st->sources[st->source_index].url) : std::string();
                AppendPlayFailLog(
                    "类型: HLS(hls.js) 线路播放失败\n影片/集名: " +
                    core::WideToUtf8(st->title_text) + "\n当前线路: " +
                    core::WideToUtf8(st->line_label) + "\n当前地址: " + cur_u +
                    "\n失败原因: " + ev + "\n");
                st->buffering = false;
                st->switching_hint = false;
                const double expect = st->switch_expect_dur > 0.0 ? st->switch_expect_dur : EffectiveDuration(st);
                const DWORD nowt = GetTickCount();
                if (st->sources.size() > 1 && st->auto_source_tried + 1 < static_cast<int>(st->sources.size()) &&
                    (st->last_hls_web_fatal == 0 || nowt - st->last_hls_web_fatal >= 8000)) {
                    const int next = PickNextSource(st, expect);
                    if (next >= 0 && next != st->source_index) {
                        st->last_hls_web_fatal = nowt;
                        ++st->auto_source_tried;
                        st->switch_expect_dur = expect;
                        st->switch_manual = false;
                        st->switching_hint = true;
                        AppendUiLog("HLSWEB auto next line #" + std::to_string(next + 1));
                        OpenSourceAt(st, next);
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                }
                if (st->hls_web) { st->hls_web->Stop(); st->hls_web.reset(); }
                st->web_host.reset();
                st->hls_web_mode = false;
                st->web_mode = false;
                st->playing = false;
                st->error_text = L"这条 HLS 线路多次重试仍无法播放，请点标题栏「切换源」换一条线路。";
                LayoutPlayer(st);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_USER + 14: {  // 网页 <video> 状态回推：lp = new VideoWebState
            auto* state = reinterpret_cast<VideoWebState*>(lp);
            if (state) {
                if (st && st->web_mode) {
                    st->web_state = *state;
                    st->playing = st->web_state.playing;
                    // 网页 / hls.js 播放的「已缓冲到哪」：页面把 <video>.buffered
                    // 末端随 TTPVS 回推，这里换算成进度条浅色缓冲段 +「正在缓冲
                    // n%」浮层。旧实现只有原生协议代理 poll_buffering 一个数据源，
                    // WebView2 引擎下 buffer_percent 永远 -1、buffer_end_sec 永远 0
                    // —— 表现就是「看不到缓冲加载进度」（其实分片一直在拉）。
                    if (st->web_state.has_video) {
                        const double wpos = st->web_state.position;
                        const double wbe = st->web_state.buffered_end;
                        if (wbe > 0.0) {
                            // 与原生路径同规则：缓冲条只进不退；位置越过末端
                            //（seek/换集/重建）才重新起算。
                            if (wpos > st->buffer_end_sec + 1.0)
                                st->buffer_end_sec = std::max(wbe, wpos);
                            else if (wbe > st->buffer_end_sec)
                                st->buffer_end_sec = wbe;
                        } else if (wpos > st->buffer_end_sec + 1.0) {
                            st->buffer_end_sec = wpos;
                        }
                        const double ahead = st->buffer_end_sec - wpos;
                        if (ahead > 0.05) {
                            int pct = static_cast<int>(ahead / 15.0 * 100.0 + 0.5);
                            st->buffer_percent = pct > 100 ? 100 : pct;
                        } else if (st->buffering) {
                            st->buffer_percent = 0;
                        } else {
                            st->buffer_percent = -1;
                        }
                    }
                    if (st->hls_web_mode) {
                        static DWORD last_hls_state_log = 0;
                        const DWORD nows = GetTickCount();
                        if (nows - last_hls_state_log >= 2000) {
                            last_hls_state_log = nows;
                            char sb[200];
                            std::snprintf(sb, sizeof(sb),
                                          "HLSWEB state pos=%.2f dur=%.2f playing=%d has=%d buf=%d end=%.2f pct=%d",
                                          st->web_state.position, st->web_state.duration,
                                          st->web_state.playing ? 1 : 0,
                                          st->web_state.has_video ? 1 : 0,
                                          st->buffering ? 1 : 0,
                                          st->buffer_end_sec, st->buffer_percent);
                            AppendUiLog(sb);
                        }
                        if (st->playing && !st->user_paused && st->web_state.position > 3.0)
                            st->resume_pos = st->web_state.position;
                        // 缓冲态只由页面 playing / waiting 事件驱动（WM_USER+60）：
                        // hls.js 调 play() 后 v.paused 立刻变 false，但首帧还没出来，
                        // 不能按 paused 提前清掉缓冲浮层。
                        if (st->buffering && st->playing &&
                            st->web_state.position > 0.5) {
                            st->buffering = false;
                            st->switching_hint = false;
                            st->auto_source_tried = 0;
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                    if (st->footer.right > st->footer.left)
                        InvalidateRect(hwnd, &st->footer, FALSE);
                }
                delete state;
            }
            return 0;
        }
        case WM_USER + 15: {  // 网页直链嗅探命中：lp = new std::string(媒体地址)
            auto* sniffed = reinterpret_cast<std::string*>(lp);
            if (!sniffed) return 0;
            const std::string media = *sniffed;
            delete sniffed;
            if (!st || !st->web_mode || media.empty() || st->hls_web_mode) return 0;
            AppendUiLog("SNIFF media=" + RedactUrl(media).substr(0, 160));
            // 拿到真实直链：把网页线路换成这条直链，走原生播放链
            //（OpenSourceAt 内部会拆网页宿主、恢复原生控制条、重新解析/HLS 代理）。
            VideoPlayerSource sniff_src;
            sniff_src.url = core::Utf8ToWide(media);
            sniff_src.name = L"网页嗅探";
            st->sources.push_back(std::move(sniff_src));
            const int idx = static_cast<int>(st->sources.size()) - 1;
            st->web_resolve_hidden = false;
            OpenSourceAt(st, idx);
            return 0;
        }
        case WM_USER + 5:  // HLS 拼接进度（百分比）
            if (st) {
                st->hls_percent = static_cast<int>(wp);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_USER + 10:  // HLS 分段 #EXTINF 之和（毫秒）→ 时长兜底
            if (st) {
                const double seconds = static_cast<double>(wp) / 1000.0;
                st->duration_hint = SafeTime(seconds);
                if (st->footer.right > st->footer.left)
                    InvalidateRect(hwnd, &st->footer, FALSE);
            }
            return 0;
        case WM_USER + 13:  // 本地代理不支持 Range（AES-128 HLS）
            if (st) {
                st->seek_unsupported = true;
                AppendUiLog("SEEK unsupported: proxy 无 Range（AES-128 HLS）");
                if (st->footer.right > st->footer.left)
                    InvalidateRect(hwnd, &st->footer, FALSE);
            }
            return 0;
        case WM_USER + 12: {  // 网页播放器请求全屏 / 退出
            if (!st) return 0;
            const bool want = wp != 0;
            AppendUiLog(std::string("WEBBFS want=") + (want ? "1" : "0") +
                        " current=" + (st->window_fullscreen ? "1" : "0"));
            if (want != st->window_fullscreen) ToggleFullscreen(st);
            return 0;
        }
        case WM_USER + 11:  // HLS 时长探测（wp=毫秒，lp=打开的序号）
            if (st && static_cast<unsigned>(lp) == st->open_serial) {
                st->duration_hint =
                    SafeTime(static_cast<double>(wp) / 1000.0);
                if (st->footer.right > st->footer.left)
                    InvalidateRect(hwnd, &st->footer, FALSE);
            }
            return 0;
        case WM_USER + 6: {  // HLS 拼接完成：lp = new std::wstring(本地 ts 路径)
            if (st) {
                std::wstring* path = reinterpret_cast<std::wstring*>(lp);
                if (path) {
                    if (!path->empty() && st->backend) {
                        st->hls_running = false;
                        st->download_running = false;
                        st->hls_prepared = *path;
                        // 拼接完成，渲染子窗口重新放回来，让 MF 把本地 ts 画出来。
                        // 先隐藏再开新引擎：避免旧引擎在可见态被拆掉时 video_host 灰闪。
                        if (st->video_host) ShowWindow(st->video_host, SW_HIDE);
                        st->opened_ok = st->backend->Open(st->video_host, *path,
                                                          {});
                        if (st->opened_ok) st->backend->Play();
                        else {
                            st->error_text = L"无法打开拼接后的视频文件";
                            if (st->video_host)
                                ShowWindow(st->video_host, SW_HIDE);
                        }
                    }
                    delete path;
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_USER + 7: {  // 解析成功：lp = new ResolvedMedia(直链 + 请求头)
            if (st) {
                ResolvedMedia* resolved = reinterpret_cast<ResolvedMedia*>(lp);
                st->resolving = false;
                if (resolved) {
                    // 播放器返回的 Referer / UA / 鉴权头必须在重开之前并进去：
                    // MF 后端、HLS 拼接线程、时长探测都读 st->open_headers。
                    for (const auto& kv : resolved->headers)
                        if (!kv.first.empty() && !kv.second.empty())
                            st->open_headers[kv.first] = kv.second;
                    if (!resolved->url.empty() &&
                        st->source_index >= 0 &&
                        st->source_index < static_cast<int>(st->sources.size())) {
                        // 把解析出的直链写回当前线路，后续「切换源」循环也用它。
                        st->sources[st->source_index].url = resolved->url;
                        OpenSourceAt(st, st->source_index);
                    }
                    delete resolved;
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_USER + 9: {  // 协议插件/解析层失败：lp = _strdup 的 UTF-8 详细原因
            // 与 WM_USER+4（MF 解码错误）分开：这里的原因必须原样透出，
            // 不能被「该线路是网页播放地址」这种笼统文案覆盖 —— 用户需要
            // 知道是哪个解析接口失败、播放页里有没有直链。
            if (st) {
                st->playing = false;
                st->resolving = false;
                st->hls_running = false;
                st->download_running = false;
                if (st->video_host) ShowWindow(st->video_host, SW_HIDE);
                if (lp) {
                    st->error_text = core::Utf8ToWide(
                        reinterpret_cast<const char*>(lp));
                    free(reinterpret_cast<void*>(lp));
                }
                if (st->error_text.empty())
                    st->error_text = L"播放地址解析失败（原因未返回）";
                // 把无法播放的源信息完整落盘：以后不用再点一遍程序，
                // 直接看 <exe>\video\play_fail.log 就能定位是哪条线路、
                // 什么地址、有没有解析接口、失败原因是什么。
                std::string log = "类型: 协议/解析层播放失败\n";
                log += "影片/集名: " + core::WideToUtf8(st->title_text) + "\n";
                log += "当前线路: " + core::WideToUtf8(st->line_label) + "\n";
                log += "线路数: " + std::to_string(st->sources.size()) +
                       "，当前序号: " + std::to_string(st->source_index + 1) + "\n";
                if (st->source_index >= 0 &&
                    st->source_index < static_cast<int>(st->sources.size()))
                    log += "当前地址: " +
                           core::WideToUtf8(st->sources[st->source_index].url) +
                           "\n";
                log += "配置解析接口(parses): " +
                       std::to_string(st->parses.size()) + " 个\n";
                log += "失败原因: " + core::WideToUtf8(st->error_text) + "\n";
                log += "该片所有线路:\n";
                for (size_t i = 0; i < st->sources.size(); ++i)
                    log += "  [" + std::to_string(i + 1) + "] " +
                           core::WideToUtf8(st->sources[i].name) + " -> " +
                           core::WideToUtf8(st->sources[i].url) + "\n";
                AppendPlayFailLog(log);
                // 同源重新解析：网页线路每次打开都会重新抓播放页、拿新令牌
                //（hhplayer 的 auth_key 是一次性/限流，重开即可恢复）。
                // 每条线路只重试一次，仍失败才进入自动换线。
                if (st->source_index >= 0 &&
                    st->same_src_retry_index != st->source_index &&
                    st->source_index <
                        static_cast<int>(st->sources.size())) {
                    const std::wstring& current =
                        st->sources[st->source_index].url;
                    const std::string current_utf8 = core::WideToUtf8(current);
                    // 网盘分享页 / JSON 数据接口重开多少次都一样，别浪费一次
                    // 重新抓页+解析，直接进入自动换线。
                    if (!LooksPlayableMediaUrl(current) &&
                        !LooksLikeHlsUrl(current) &&
                        !IsCloudShareUrl(current_utf8) &&
                        !LooksLikeJsonApiUrl(current_utf8)) {
                        st->same_src_retry_index = st->source_index;
                        st->resolve_retry_pending = true;
                        SetTimer(hwnd, 2, 700, nullptr);
                        AppendUiLog(
                            "RETRY same-source resolve #" +
                            std::to_string(st->source_index + 1) + " " +
                            core::WideToUtf8(st->sources[st->source_index].name));
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                }
                // 同一集的其它线路先试一遍再去开网页：影视仓的「多线」里经常
                // 只有首条线路挂了（域名停用 / token 过期），以前会直接退回
                // 内嵌网页，看起来就是「一开播就变网页、而且根本播不了」。
                if (st->sources.size() > 1 && st->source_index >= 0 &&
                    st->auto_source_tried + 1 <
                        static_cast<int>(st->sources.size())) {
                    // 出过画面后的换源受全局冷却（防链式切换）；从没出过
                    // 画面的首播失败换线不受限（快速试错）。
                    if (st->got_ready &&
                        GetTickCount() - st->last_switch_tick < 12000)
                        return 0;
                    const double expect = AutoSwitchExpectDuration(st);
                    const int next = PickNextSource(st, expect);
                    if (next >= 0 && next != st->source_index) {
                        st->last_switch_tick = GetTickCount();
                        ++st->auto_source_tried;
                        // 后续新源首帧拿到时长时继续沿用这个基准校验。
                        st->switch_expect_dur = expect;
                        st->switch_manual = false;
                        AppendUiLog("AUTO next source #" +
                                    std::to_string(next + 1) + " " +
                                    core::WideToUtf8(st->sources[next].name) +
                                    " expect_dur=" + std::to_string(expect));
                        OpenSourceAt(st, next);
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    AppendUiLog("AUTO skip resolve-fail switch: no "
                                "duration-compatible source expect_dur=" +
                                std::to_string(expect));
                }
                // 所有解析接口都失败：官方网页线路直接在播放窗内加载网页播放，
                // 不再只显示「播放失败」。（直链媒体 / 无工厂时返回 false）
                if (TryStartWebFallback(st)) {
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_USER + 8: {  // MF 直连 HLS 超时 → 回退到「全量拼接」路径
            if (st && st->hls_direct && !st->got_ready) {
                st->hls_direct = false;
                if (st->backend) st->backend->Close();
                st->opened_ok = false;
                if (st->source_index >= 0 &&
                    st->source_index < static_cast<int>(st->sources.size())) {
                    const VideoPlayerSource src = st->sources[st->source_index];
                    if (st->hls_shared) st->hls_shared->cancel = true;
                    st->hls_shared.reset();
                    StartHlsConcat(st, src);
                }
            }
            return 0;
        }
        case WM_DESTROY:
            // ★ 2026-12-04 用户反馈「视频窗口关闭时不应该隐藏鼠标指针」：
            //   全屏隐藏用的是全局 ShowCursor(FALSE)（引用计数）。若在全屏
            //   隐藏态直接点关闭/Alt+F4，不会走 ToggleFullscreen 的退出分支，
            //   计数永远停在 -1，整个系统的鼠标指针都被隐藏。销毁前必须配对
            //   恢复；SetCursorHidden 内部有状态位保护，未隐藏时调用无副作用。
            if (st) SetCursorHidden(st, false);
            // 关闭时记住位置/大小。GetWindowPlacement 的 rcNormalPosition 是
            // 「还原态」矩形，全屏/最大化时保存的也仍是上次的窗口位置。
            SaveVideoWindowPlacement(hwnd);
            KillTimer(hwnd, 3);
            if (st && !st->history_id.empty()) {
                const double pos = CurrentPosition(st);
                const double dur = EffectiveDuration(st);
                UpdateVideoHistoryProgress(
                    st->history_id, st->current_ep,
                    pos > 0.0 ? static_cast<int>(pos * 1000) : 0,
                    dur > 0.0 ? static_cast<int>(dur * 1000) : 0);
                AppendUiLog("HISTORY close save id=" +
                            core::WideToUtf8(st->history_id) + " pos=" +
                            std::to_string(static_cast<int>(pos)) + "s");
            }
            if (st && st->hls_shared) st->hls_shared->cancel = true;
            if (st) CloseProtocolSession(st);   // 协议插件会话（VPClose 内部 join）
            if (st && st->backend) st->backend->Close();
            if (st && st->hls_web) { st->hls_web->Stop(); st->hls_web.reset(); }
            if (st) { st->hls_web_mode = false; st->web_host.reset(); st->web_mode = false; }
            if (st) { delete st; g_player = nullptr; }
            return 0;
        case WM_USER + 1:  // on_ready：有画面了
            if (st) {
                st->got_ready = true;
                st->playing = true;
                // 糊/清晰判定数据（2026-11-25 用户反馈「小窗口放大很糊、
                // 大窗口切源再播很清晰」）：记录**源分辨率**与**呈现窗口
                // 尺寸**。若 native 随打开时窗口变小 → 分辨率协商问题；
                // 若 native 恒为低清 → 是该线路码率问题（换源即高清）。
                {
                    int vw = 0, vh = 0;
                    if (st->backend) st->backend->GetVideoSize(&vw, &vh);
                    // 比例修复：异步轮询拿到尺寸前 video_w/h=0 → FitVideoRect
                    // 铺满 →「首次进入分辨率比例有问题」。首帧就绪时立即写回
                    // 并重排，把铺满期从 ~2s 缩到 0（轮询路径仅作后续兜底）。
                    if (vw > 0 && vh > 0 &&
                        (vw != st->video_w || vh != st->video_h)) {
                        st->video_w = vw;
                        st->video_h = vh;
                        LayoutPlayer(st);
                    }
                    RECT hr{};
                    if (st->video_host) GetClientRect(st->video_host, &hr);
                    AppendUiLog("READY video_native=" + std::to_string(vw) +
                                "x" + std::to_string(vh) + " host=" +
                                std::to_string(hr.right) + "x" +
                                std::to_string(hr.bottom) + " line=" +
                                core::WideToUtf8(st->line_label));
                }
                // 出画面 = 本条线路可用：恢复预算重置、缓冲状态清零。
                // ★ 2026-12-10：预算 4 次 + 单线路累计重载上限 4 次：
                //   同一线路先反复按当前位置重开，仍不行才自动换源。
                st->recover_budget = kMaxSameSourceReloads;
                st->error_retry_count = 0;
                st->error_retried = false;
                st->buffering = false;
                st->stall_rounds = 0;
                st->switching_hint = false;   // 换线完成（或本来就没换）
                st->ready_tick = GetTickCount();   // 片头缓冲期预判冷却起点
                // 换源续播诊断（用户反馈「第二次播放进度被重置」）：无条件
                // 记录 pending/applied/dur，没走到 seek 一眼可定位哪环断了。
                {
                    char rt[200];
                    std::snprintf(rt, sizeof(rt),
                                  "RESUME check pending=%d applied=%d dur=%.1f "
                                  "pos=%.1f",
                                  st->pending_start_ms,
                                  st->start_applied ? 1 : 0,
                                  EffectiveDuration(st), CurrentPosition(st));
                    AppendUiLog(rt);
                }
                // 多源速度对比：首帧就绪后后台测各候选源（只测一次）。
                StartSourceSpeedProbe(st);
                st->auto_source_tried = 0;   // 出画面即视为本条线路可用
                st->same_src_retry_index = -1;   // 下一条故障线路仍可同源重试
                st->resolve_retry_pending = false;
                KillTimer(hwnd, 2);
                // 续播：首帧就绪后跳到上次位置（只跳一次；换集/换片会重置）。
                if (!st->start_applied && st->pending_start_ms > 1) {
                    st->start_applied = true;
                    double target = st->pending_start_ms / 1000.0;
                    const double dur = EffectiveDuration(st);
                    if (dur > 0.0)
                        target = std::min(target, std::max(0.0, dur - 2.0));
                    if (target > 1.0) {
                        SeekTo(st, target);
                        AppendUiLog("HISTORY resume " +
                                    std::to_string(static_cast<int>(target)) +
                                    "s id=" + core::WideToUtf8(st->history_id));
                    }
                    st->pending_start_ms = 0;
                }
                // 协议插件解析/缓冲期间用过这两个标志；出画面后必须清掉，
                // 否则中央浮层会一直盖着「正在解析…/正在缓冲 0%」。
                st->resolving = false;
                st->hls_running = false;
                // 直连 HLS 成功 → 取消兜底回退线程（它 8 秒后会误触发回退）。
                if (st->hls_direct) {
                    st->hls_direct = false;
                    if (st->hls_shared) st->hls_shared->cancel = true;
                }
                // 真正出画面时才把渲染子窗口放出来（此前为了露出浮层藏起来了）。
                // 网页兜底模式下画面区归 WebView2，不能再把 MF 子窗口放出来。
                if (st->video_host && !st->web_mode)
                    ShowWindow(st->video_host, SW_SHOW);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_USER + 2:  // on_playing
            if (st) {
                const bool now_playing = (wp != 0);
                // 状态变化才记：卡住诊断需要区分「后端自己停了」与「还在跑」。
                if (now_playing != st->playing)
                    AppendUiLog(std::string("PLAYBACK playing=") +
                                (now_playing ? "1" : "0") + " pos=" +
                                std::to_string(CurrentPosition(st)));
                st->playing = now_playing;
                if (st->footer.bottom > st->footer.top)
                    InvalidateRect(hwnd, &st->footer, FALSE);
            }
            return 0;
        case WM_USER + 3:  // on_end
            if (st) {
                st->playing = false;
                const double pos = CurrentPosition(st);
                const double dur = EffectiveDuration(st);
                AppendUiLog("PLAYBACK end pos=" + std::to_string(pos) +
                            " dur=" + std::to_string(dur));
                // 提前断流：代理流在播放中途 EOF（分片等待失败 break → chunked
                // 正常收尾），MF 当成「播完」但时长才走了一半（真机日志：
                // end pos=1507 dur=2939）。这不是正常结束，自动重开续播 /
                // 换源，而不是停在半路。
                if (!st->web_mode && dur > 0.0 && pos > 10.0 &&
                    pos < dur * 0.95) {
                    AutoRecoverPlayback(st, "premature-end");
                    return 0;
                }
                // 正常播完：清进度基准（避免下一条换线 resume 到片尾）。
                st->resume_pos = 0.0;
                if (st->footer.bottom > st->footer.top)
                    InvalidateRect(hwnd, &st->footer, FALSE);
            }
            return 0;
        case WM_USER + 20: {  // 协议会话 END/ERROR：UI 交还 session 引用
            // 监控线程独占 Close；这里只负责让 UI 不再持有悬空指针。
            // ★ 必须校验 session 是否仍是当前会话：WM_USER+3 的自动换源可能
            //   已经开启了新会话，此时绝不能误取消新会话的 proto_cancel。
            ProtocolSession* ended = reinterpret_cast<ProtocolSession*>(lp);
            if (st && ended && st->proto_session == ended) {
                AppendUiLog(
                    "PROTO session released session=" +
                    std::to_string(reinterpret_cast<uintptr_t>(ended)));
                st->proto_session = nullptr;
                if (st->proto_cancel) {
                    st->proto_cancel->cancelled = true;
                    st->proto_cancel.reset();
                }
            }
            return 0;
        }
        case WM_USER + 16:  // 缓冲开始（MF WAITING / STALLED）
            // ★ 用户主动暂停时 MF 同样会发 WAITING（暂停=不再读流），这不是
            //   卡住。若照单全收，10s 后就会触发「缓冲超时恢复」重建并自动
            //   续播、再连锁预判换源（真机日志 2026-11-27）。暂停期间忽略。
            if (st && !st->web_mode && !st->user_paused) {
                if (!st->buffering)
                    AppendUiLog("BUFFERING on pos=" +
                                std::to_string(CurrentPosition(st)));
                st->buffering = true;
                st->buffering_tick = GetTickCount();
                InvalidateRect(hwnd, nullptr, FALSE);   // 画「正在缓冲」浮层
            }
            return 0;
        case WM_USER + 17:  // 缓冲恢复（MF PLAYING）
            if (st) {
                if (st->buffering)
                    AppendUiLog("BUFFERING off pos=" +
                                std::to_string(CurrentPosition(st)));
                st->buffering = false;
                InvalidateRect(hwnd, nullptr, FALSE);   // 清浮层
                // MF 已报 PLAYING：之前排队的预判换源作废。
                CancelPendingSwitch(st, "mf-playing");
            }
            return 0;
        case WM_USER + 18: {  // AutoRecover 请求自动换下一条源（带时长校验）
            std::string reason;
            if (lp) {
                reason = reinterpret_cast<const char*>(lp);
                free(reinterpret_cast<void*>(lp));
            }
            // ★ 执行前复核：排队期间若数据/声音已恢复（或请求已过期），
            //   直接撤销，不再换源（用户 16:35 反馈「过去了还换源」）。
            if (st && !st->pending_switch_reason.empty()) {
                const bool recovered =
                    !st->buffering && st->buffer_percent > 0 &&
                    st->buffer_end_sec > CurrentPosition(st) + 0.5;
                const bool stale =
                    GetTickCount() - st->pending_switch_tick > 30000;
                if (recovered || stale) {
                    AppendUiLog(std::string("SWITCH skip (") +
                                (recovered ? "recovered" : "stale") +
                                ") reason=" + reason);
                    CancelPendingSwitch(st, recovered ? "dispatch-recovered"
                                                      : "dispatch-stale");
                    return 0;
                }
                // 请求有效：消费掉，后续跳过/成功都不应重复触发。
                st->pending_switch_reason.clear();
                st->pending_switch_tick = 0;
            }
            if (st && st->sources.size() > 1 && st->source_index >= 0 &&
                st->auto_source_tried + 1 <
                    static_cast<int>(st->sources.size())) {
                // 自动换源全局冷却：预判/恢复/时长校验/错误换源互相叠加会
                // 链式触发（用户反馈「频繁切换源」）——12s 内只换一次。
                if (GetTickCount() - st->last_switch_tick < 12000) {
                    st->switching_hint = false;
                    AppendUiLog("SWITCH cooldown active, skip reason=" +
                                reason);
                    return 0;
                }
                st->last_switch_tick = GetTickCount();
                ++st->auto_source_tried;
                // 换源前记录总时长：新源时长首次可得时校验是否同一内容
                //（差 >5% 且 >60s → 继续换，见定时器里的 switch_expect_dur）。
                const double expect = EffectiveDuration(st);
                // 选优：时长匹配（测速已知时前置排除）+ 速度最快的候选。
                const int next = PickNextSource(st, expect);
                if (next < 0 || next == st->source_index) {
                    st->switching_hint = false;   // 没换成，别卡住提示浮层
                    return 0;
                }
                st->switch_expect_dur = expect > 0.0 ? expect : 0.0;
                st->switch_manual = false;
                st->switching_hint = true;   // 浮层提示「正在切换线路…」
                AppendUiLog("AUTO next source after " +
                            (reason.empty() ? std::string("recover")
                                            : reason) +
                            " #" + std::to_string(next + 1) + " " +
                            core::WideToUtf8(st->sources[next].name) +
                            " expect_dur=" + std::to_string(expect));
                OpenSourceAt(st, next);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else {
                AppendUiLog("RECOVER give_up (no more sources) reason=" +
                            reason);
            }
            return 0;
        }
        case WM_USER + 19: {  // 多源测速结果合并（lp = new vector<Result>）
            auto* results =
                reinterpret_cast<std::vector<SourceSpeedResult>*>(lp);
            if (st && results) {
                if (st->source_speeds.size() < st->sources.size())
                    st->source_speeds.resize(st->sources.size());
                for (const auto& r : *results) {
                    if (r.index < 0 ||
                        r.index >= static_cast<int>(st->source_speeds.size()))
                        continue;
                    st->source_speeds[r.index].kbps = r.kbps;
                    st->source_speeds[r.index].dur = r.dur;
                    char t[320];
                    std::snprintf(
                        t, sizeof(t),
                        "SPEED #%d name=%s kbps=%d dur=%.0f list_ms=%d "
                        "seg_ms=%d",
                        r.index + 1,
                        r.index < static_cast<int>(st->sources.size())
                            ? core::WideToUtf8(st->sources[r.index].name)
                                  .c_str()
                            : "?",
                        r.kbps, r.dur, r.list_ms, r.seg_ms);
                    AppendUiLog(t);
                }
            }
            delete results;
            return 0;
        }
        case WM_USER + 4: {  // on_error
            if (st) {
                // 后端错误原文必须落盘：以前只进 UI浮层，事后无法分析
                // 「卡住」到底是解码错误还是网络错误。
                if (lp) {
                    AppendUiLog("ERROR backend: " +
                                std::string(reinterpret_cast<const char*>(lp))
                                    .substr(0, 400));
                }
                // ★ 本地 HLS 代理偶发断流（分片暂未就绪 / 旧 RANGE probe 抢
                //   资源）会让 MF 在开播几秒后报「解码或网络错误」。第一次
                //   ERROR 不直接判死，按**失败前的显示位置**重开一次。
                //   ⚠ 2026-12-07 修正：旧实现 ResetPlayClock(0) + 打开不带
                //   /s/ 起点的原始 URL，等于从 0 重播；而 MF 仍按旧位置发
                //   Range 请求，代理前沿冲突（真机 hls_fail.log 里 index=0
                //   自愈 5 次后放弃），画面停住、进度从 0 空跑。现在优先
                //   带 /s/<pos>/<tick>/ 起点重开，保留用户当前位置。
                //   ★ 2026-12-10：从「只重试一次」改为最多 kMaxErrorRetries
                //   次同源重建，全部失败才允许自动换源；每次都带 /s/<pos>/。
                //   error_retried 在换源/换集/READY 时清零，不会无限重试。
                if (st->error_retry_count < kMaxErrorRetries &&
                    !st->web_mode &&
                    NeedsRestartSeek(st) && st->backend && st->video_host) {
                    ++st->error_retry_count;
                    st->error_retried = true;
                    if (lp) {
                        st->error_text = core::Utf8ToWide(
                            reinterpret_cast<const char*>(lp));
                        free(reinterpret_cast<void*>(lp));
                        lp = 0;   // 下面的正常路径不要二次 free
                    }
                    const double failed_pos = CurrentPosition(st);
                    bool retried = false;
                    if (failed_pos >= 1.0) {
                        // RestartProxyAt 内部生成新 tick 的 /s/<pos>/ URL
                        // 并 ResetPlayClock(pos)：画面与进度一起续上。
                        retried = RestartProxyAt(st, failed_pos);
                        char t[160];
                        std::snprintf(t, sizeof(t),
                                      "ERROR auto-retry #%d at %.1f %s",
                                      st->error_retry_count, failed_pos,
                                      retried ? "OK" : "FAILED");
                        AppendUiLog(t);
                    } else {
                        // 位置还在片头（<1s）：不带起点的原始 URL 与 /s/0
                        // 等价，保留旧行为给首帧偶发错误一次机会。
                        ResetPlayClock(st, 0.0);
                        retried = (st->backend->Open(
                                       st->video_host, st->protocol_media_url,
                                       {}) != 0);
                        st->opened_ok = retried;
                        if (retried) {
                            char h[160];
                            std::snprintf(h, sizeof(h),
                                          "ERROR auto-retry #%d original "
                                          "proxy url (at head)",
                                          st->error_retry_count);
                            AppendUiLog(h);
                        }
                    }
                    if (retried) {
                        st->backend->Play();
                        st->playing = true;
                        st->user_paused = false;   // 重新打开即播放
                        st->got_ready = true;
                        st->resolving = false;
                        st->hls_running = false;
                        st->download_running = false;
                        st->buffering = false;
                        st->error_text.clear();
                        ShowWindow(st->video_host, SW_SHOW);
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    // 重开失败：保留 error_text，继续走下面的错误显示
                    // 与自动换源；绝不退回不带起点的 URL 从头重播。
                }
                st->playing = false;
                st->download_running = false;   // 下载回退失败也要复位浮层状态
                // MF 直连 HLS 报错 = 本机没有 HLS 源 → 不算失败，回退拼接。
                if (st->hls_direct) {
                    st->hls_direct = false;
                    if (st->backend) st->backend->Close();
                    st->opened_ok = false;
                    if (st->source_index >= 0 &&
                        st->source_index < static_cast<int>(st->sources.size())) {
                        const VideoPlayerSource src = st->sources[st->source_index];
                        if (st->hls_shared) st->hls_shared->cancel = true;
                        st->hls_shared.reset();
                        StartHlsConcat(st, src);
                    }
                    return 0;
                }
                // 同样要藏渲染子窗口，否则父窗的「播放失败」浮层被它盖住。
                if (st->video_host) ShowWindow(st->video_host, SW_HIDE);
                if (lp) {
                    st->error_text = core::Utf8ToWide(
                        reinterpret_cast<const char*>(lp));
                    free(reinterpret_cast<void*>(lp));
                }
                // 地址本身不像直链媒体（扩展名既不是 m3u8/mp4/flv/mkv）时，
                // 多半是 CMS 给的「网页播放地址」（HTML 页面，如
                // https://host/play/xxxx）。这时笼统的「解码或网络错误」对用户
                // 毫无意义 —— 换成能照着做的提示。⚠ 只在**已经报错**的前提下改写
                // 文案，不会误伤扩展名缺失但其实能播的直链。
                if (st->source_index >= 0 &&
                    st->source_index < static_cast<int>(st->sources.size()) &&
                    !LooksPlayableMediaUrl(st->sources[st->source_index].url)) {
                    if (st->parses.empty()) {
                        st->error_text =
                            L"该线路是网页播放地址（不是直链媒体文件），且当前"
                            L"没有配置任何解析接口，播放器无法直接播放。\n\n"
                            L"请在 TTPlayer\\video\\protocols\\builtin_parses.json"
                            L" 里填入可用的解析接口（jx 接口，地址含 ?url= ），"
                            L"或导入带 parses 段的影视仓配置；也可点标题栏"
                            L"「切换源」换一条 m3u8/mp4 直链线路。";
                    } else {
                        st->error_text =
                            L"该线路是网页播放地址，已尝试内置/配置里的解析接口，"
                            L"但都没能解出直链（接口可能已失效或不支持该站点）。\n\n"
                            L"请更新 TTPlayer\\video\\protocols\\builtin_parses.json"
                            L" 中的解析接口地址，或导入带 parses 段的影视仓配置；"
                            L"也可点标题栏「切换源」换一条 m3u8/mp4 直链线路。";
                    }
                }
                // 同集还有其它线路时，解码/网络错误也自动换下一条：这类错误
                // 同样常是本条线路的问题（直播看板分片 404、CDN 丢包），
                // 以前只提示错误、要用户手动点「切换源」。
                // 只在「这一条从没出过画面」或「多次同源重建仍失败」时换，
                // 避免把偶发的解码抖动当成线路故障。
                if (!st->web_mode && (!st->got_ready ||
                    st->error_retry_count >= kMaxErrorRetries) &&
                    st->sources.size() > 1 && st->source_index >= 0 &&
                    st->auto_source_tried + 1 <
                        static_cast<int>(st->sources.size())) {
                    if (st->got_ready &&
                        GetTickCount() - st->last_switch_tick < 12000)
                        return 0;
                    const double expect = AutoSwitchExpectDuration(st);
                    const int next = PickNextSource(st, expect);
                    if (next >= 0 && next != st->source_index) {
                        st->last_switch_tick = GetTickCount();
                        ++st->auto_source_tried;
                        st->switch_expect_dur = expect;
                        st->switch_manual = false;
                        AppendUiLog("AUTO next source after play error #" +
                                    std::to_string(next + 1) + " " +
                                    core::WideToUtf8(st->sources[next].name) +
                                    " expect_dur=" + std::to_string(expect));
                        OpenSourceAt(st, next);
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    AppendUiLog("AUTO skip play-error switch: no "
                                "duration-compatible source expect_dur=" +
                                std::to_string(expect));
                }
                // 网页线路解析/代理播放失败：同样回退到内嵌网页播放。
                if (TryStartWebFallback(st)) {
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_ENTERSIZEMOVE:
            if (st) {
                GetWindowRect(hwnd, &st->move_start_rect);
                GetCursorPos(&st->move_start_cursor);
                st->move_anchored = true;
            }
            break;
        case WM_MOVING: {
            // 拖动标题栏时把窗口边缘吸附到工作区 / 其它 TTPlayer 窗口边缘。
            // 全屏态不允许拖动吸附（全屏由 ToggleFullscreen 管）。
            if (st && !st->window_fullscreen && !IsZoomed(hwnd) && lp) {
                RECT* proposed = reinterpret_cast<RECT*>(lp);
                if (st->move_anchored) {
                    // ★ 2026-12-20：必须用「拖动起点矩形 + 光标总位移」重算，
                    //   不能在上一次已吸附的 proposed 上继续吸附。否则每帧只
                    //   移动 1px 又被 10px 阈值拉回，窗口会一直黏在吸附边，
                    //   拖很远也脱离不了（用户反馈）。
                    POINT cur{};
                    GetCursorPos(&cur);
                    RECT r = st->move_start_rect;
                    OffsetRect(&r, cur.x - st->move_start_cursor.x,
                               cur.y - st->move_start_cursor.y);
                    SnapVideoWindowMoving(hwnd, &r);
                    *proposed = r;
                } else {
                    SnapVideoWindowMoving(hwnd, proposed);
                }
            }
            return TRUE;
        }
        case WM_SIZING: {
            // 拖边框缩放时吸附正在拖的那条边（与主窗/音乐窗手感一致）。
            if (st && !st->window_fullscreen && lp)
                SnapVideoWindowSizing(hwnd, reinterpret_cast<RECT*>(lp), wp);
            return TRUE;
        }
        case WM_EXITSIZEMOVE:
            if (st) st->move_anchored = false;
            // 拖动/缩放结束就落盘：即使进程随后被强杀，下次仍回到这个位置。
            SaveVideoWindowPlacement(hwnd);
            break;
        case WM_SIZE:
            LayoutPlayer(st);
            ApplyWindowRegionForState(st);  // 与 ToggleFullscreen 同一个入口，不再三处重复
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case WM_SETCURSOR: {
            // 光标随内容变化：控制栏按钮 / 进度条 / 音量条用小手，其它区域
            // 保持箭头（此前窗口类没设 hCursor，整窗永远是箭头，按钮上也没有
            // 「可点」提示，和音乐窗的「全是手」是同一类问题）。
            if (!st) break;
            const UINT hit = LOWORD(lp);
            // ★ 边框缩放带必须显式给缩放光标：这是无边框 WS_POPUP 窗，默认
            //   WM_SETCURSOR 处理只会套用窗口类的箭头，不会按 HTLEFT/HTTOP
            //   这类命中码换成双向箭头（用户反馈「能拖大，但光标不变」）。
            if (hit != HTCLIENT) {
                LPCTSTR cursor_id = nullptr;
                switch (hit) {
                    case HTLEFT: case HTRIGHT:
                        cursor_id = IDC_SIZEWE; break;
                    case HTTOP: case HTBOTTOM:
                        cursor_id = IDC_SIZENS; break;
                    case HTTOPLEFT: case HTBOTTOMRIGHT:
                        cursor_id = IDC_SIZENWSE; break;
                    case HTTOPRIGHT: case HTBOTTOMLEFT:
                        cursor_id = IDC_SIZENESW; break;
                    case HTCAPTION:
                        cursor_id = IDC_ARROW; break;
                    default:
                        break;
                }
                if (!cursor_id) break;
                SetCursor(LoadCursorW(nullptr, cursor_id));
                return TRUE;
            }
            // 控制条隐藏期间连鼠标指针一起隐藏，观感与其它播放器一致。
            if (ControlsHidden(st)) { SetCursor(nullptr); return TRUE; }
            POINT p{};
            GetCursorPos(&p);
            ScreenToClient(hwnd, &p);
            const bool hand = HitTestId(st, p) != 0;
            SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        case WM_NCHITTEST: {
            // 真全屏：一律 HTCLIENT，不再返回四边缩放带 / 标题栏拖动命中，
            // 否则鼠标靠近屏幕边缘仍出现「窗口边框可缩放」的观感与光标。
            if (st && st->window_fullscreen) return HTCLIENT;
            const LRESULT base = DefWindowProcW(hwnd, msg, wp, lp);
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &p);
            if (st && st->skinned && !ControlsHidden(st)) {
                // 标题条（不含按钮）当作拖动条
                if (PtInRect(&st->title, p) &&
                    !PtInRect(&st->close_btn, p) &&
                    !PtInRect(&st->source_btn, p))
                    return HTCAPTION;
                // 四边 + 四角缩放带：必须用**客户区**边界。以前用
                // st->content.bottom（= 控制栏顶）判断下边，鼠标一进控制栏
                // 就被当成底部缩放带，光标永远是双向箭头（用户实测）。
                RECT cc{};
                GetClientRect(hwnd, &cc);
                const int band = frame::kResizeBand;
                const bool top = p.y < band;
                const bool bottom = p.y >= (cc.bottom - band);
                const bool left = p.x < band;
                const bool right = p.x >= (cc.right - band);
                if (top && left) return HTTOPLEFT;
                if (top && right) return HTTOPRIGHT;
                if (bottom && left) return HTBOTTOMLEFT;
                if (bottom && right) return HTBOTTOMRIGHT;
                if (top) return HTTOP;
                if (bottom) return HTBOTTOM;
                if (left) return HTLEFT;
                if (right) return HTRIGHT;
                return HTCLIENT;
            }
            if (st && !st->skinned && !ControlsHidden(st)) {
                // 客户区顶部的标题栏充当拖动条（保留边缘调整大小）。
                if (base == HTCLIENT &&
                    PtInRect(&st->title, p) &&
                    !PtInRect(&st->close_btn, p) && !PtInRect(&st->fs_btn, p))
                    return HTCAPTION;
            }
            return base;
        }
        case WM_NCLBUTTONDBLCLK:
            // ★ 双击标题栏（WM_NCHITTEST 返回 HTCAPTION 的区域）会被
            //   DefWindowProc 当成「最大化/还原」。这是无边框 WS_POPUP 窗，
            //   最大化后就是铺满工作区、四周没有可抓边框的「窗口化全屏」，
            //   用户拖不动也改不了尺寸，而且会被存成 maximized:true 下次启动
            //   直接复现（用户反馈「软件打开就是窗口化全屏状态，无法修改尺寸」）。
            //   视频窗没有「最大化」这个概念，双击一律吞掉。
            return 0;
        case WM_GETMINMAXINFO: {
            // 兜底：任何途径（系统手势 / 外部工具）触发最大化时，把最大化
            // 尺寸限制成正常窗口大小，绝不允许出现无边框铺满屏幕的状态。
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            if (mmi) {
                mmi->ptMaxSize.x = 880;
                mmi->ptMaxSize.y = 540;
                mmi->ptMaxTrackSize.x = 16384;
                mmi->ptMaxTrackSize.y = 16384;
            }
            return 0;
        }
        case WM_ERASEBKGND:
            // WM_PAINT 会全量重绘整个客户区（皮肤背景 + 标题 + 控制栏），无需擦除
            // 背景；默认擦除会用 BLACK_BRUSH 把整窗刷黑，与重绘之间存在可见的「黑闪」，
            // 切换源 / 缓冲 / 出错时的整窗闪烁即源于此。直接返回已处理，消除闪烁。
            return 1;
// ── 控制栏绘制（抽离自 WM_PAINT）：父窗（非全屏）与 footer overlay
//    （全屏浮在视频上）共用。dc 已是调用方的后台位图。
case WM_PAINT: {
            if (!st) break;
            PAINTSTRUCT ps{};
            HDC screen = BeginPaint(hwnd, &ps);            RECT c{};
            GetClientRect(hwnd, &c);
            const bool hide = ControlsHidden(st);
            // ---- 整窗双缓冲 ------------------------------------------------
            // 以前直接画到窗口 DC：hover / 点击 / 250ms 定时器每次都会让屏幕
            // 逐块刷新（背景先黑一下再画控件），肉眼就是「整窗闪烁」。现在全部
            // 画进后台位图，最后一次 BitBlt 上屏，屏幕只会一次性更新。
            HDC dc = screen;
            HDC back_dc = nullptr;
            HBITMAP back_bmp = nullptr;
            HGDIOBJ back_old = nullptr;
            const int cw = c.right - c.left, ch = c.bottom - c.top;
            if (cw > 0 && ch > 0) {
                back_dc = CreateCompatibleDC(screen);
                if (back_dc) {
                    back_bmp = CreateCompatibleBitmap(screen, cw, ch);
                    if (back_bmp) {
                        back_old = SelectObject(back_dc, back_bmp);
                        dc = back_dc;
                    } else {
                        DeleteDC(back_dc);
                        back_dc = nullptr;
                    }
                }
            }
            // ★ 全屏不画皮肤位图：九宫格里含左 8 / 右 9 / 上 31 / 下 31 的
            //   边框像素，旧代码无条件 PaintBackground 导致全屏四周仍留一圈
            //   「窗口边框」。全屏只铺纯色底，边界与显示器完全贴合。
            if (st->skinned && !st->window_fullscreen) {
                // 兜底底色：皮肤位图里完全透明的像素（圆角 / 左侧 logo）不再
                // 露出未绘制的黑色。WM_ERASEBKGND 已被吃掉，不先铺底就是黑块。
                theme::FillSolidRect(dc, c, kVidBg);
                // 九宫格铺满皮肤位图：边框 / 标题条 / 内容区保持原始像素，
                // 只有 content 区随窗口变大 —— 与音乐窗同一套绘制管线。
                frame::PaintBackground(dc, *st->browser_skin, st->skin_layout, c);
                // 与音乐窗（musicfree_browser_window.cpp PaintFrame）完全同一套：
                // 窗口被拉宽后九宫格顶行中间格会被横向拉伸，把皮肤位图里自带的
                // 标题文字 / 左上角 logo 拉成变形条。这里按 1:1 从源位图重画
                // 左上角标题区，右侧渐变继续跟随窗口拉伸 —— 左上角因此与音乐窗
                // 逐像素一致（不再用取样色整块覆盖）。
                {
                    const int natural_w = st->skin_layout.natural.cx;
                    if (natural_w > 0 && (c.right - c.left) > natural_w) {
                        const int cluster_right = std::max(
                            std::max(st->browser_skin->backward.bounds.right,
                                     st->browser_skin->forward.bounds.right),
                            st->browser_skin->refresh.bounds.right);
                        const int title_w = std::min(
                            natural_w,
                            std::max(160, cluster_right + 6));
                        const int paint_h = st->skin_layout.resize_rect.top > 0
                            ? std::min<int>(st->skin_layout.resize_rect.top, 31)
                            : 31;
                        st->browser_skin->background.image.Draw(
                            dc, 0, 0, title_w, paint_h,
                            0, 0, title_w, paint_h, st->skin_transparent);
                    }
                }
                // 隐藏控制条时标题栏仍要画（窗口最大化 ≠ 真全屏）：否则连
                // 关闭按钮都消失，用户只能靠 Alt+F4 退出。
                if (!hide || !st->window_fullscreen) {
                    // 关闭按钮用皮肤自带位图（hover 高亮由状态帧体现）。
                    skin::DrawFrameButton(dc, st->browser_skin->close, st->close_btn,
                                          st->hover_id == 1 ? 1 : 0,
                                          st->skin_transparent);
                }
                // 视频区铺深色底：皮肤内容区本身是**白色**的，白底既看不出视频
                // 区域边界，浮层文字（kVidDim 灰蓝）也几乎不可见 —— 播放失败时
                // 用户只看到一片空白，没有任何提示（用户反馈「一直无法正常播放」）。
                // 真正出画面时 MF 的渲染子窗口负责画面；父窗只负责 letterbox
                // 黑边。WS_CLIPCHILDREN 会自动裁掉子窗口覆盖区，所以可以安全
                // 地把整个 content 铺黑，只有等比矩形之外的部分会被画出来。
                theme::FillSolidRect(dc, st->content, RGB(0, 0, 0));
            } else {
                theme::FillSolidRect(dc, c, kVidBg);
                if (st->content.right > st->content.left)
                    theme::FillSolidRect(dc, st->content, RGB(0, 0, 0));
            }
            // 控制条隐藏时把原本控制栏那条也填黑（只补背景色，几何不变），
            // 避免底部留下一条与控制栏等高的深色块。
            if (hide) theme::FillSolidRect(dc, st->footer, RGB(0, 0, 0));
            // 真全屏隐藏时连标题栏一起不画；窗口最大化隐藏只收控制条，标题栏
            // 保留（footer 已清空，下面的控制栏段本身不会绘制）。
            if (!hide || !st->window_fullscreen) {
                // 全屏没有标题栏 / 关闭按钮；只保留底部自绘控制条。
                if (!st->window_fullscreen) {
                // ---- 标题栏 -------------------------------------------------
                if (!st->skinned) {
                    theme::FillSolidRect(dc, st->title, kVidBar);
                    theme::FillSolidRect(dc, {st->title.left, st->title.bottom - 2,
                                              st->title.right, st->title.bottom},
                                         kVidAccent);
                }
                // 皮肤标题栏：标题文字与左上角 logo 都由皮肤位图自带（和音乐窗
                // 一致），这里不再叠加应用图标 / 片名，否则会和皮肤标题重叠。
                // 只有无皮肤兜底形态才自绘图标 + 标题 + 线路标签。
                if (!st->skinned) {
                    // 左上角应用图标：WS_POPUP 自绘窗不会自动显示图标。
                    const int icon_y = (st->title.bottom - 16) / 2;
                    HICON ic = st->app_icon ? st->app_icon
                                            : LoadIconW(nullptr, IDI_APPLICATION);
                    if (ic)
                        DrawIconEx(dc, 9, icon_y > 0 ? icon_y : 0, ic, 16, 16,
                                   0, nullptr, DI_NORMAL);
                    // 标题：白字 + 1px 暗影，保证在任意底色可读。
                    theme::DrawTextIn(dc,
                                      {st->title_rect.left + 1,
                                       st->title_rect.top + 1,
                                       st->title_rect.right + 1,
                                       st->title_rect.bottom + 1},
                                      st->title_text.c_str(), RGB(0, 0, 0),
                                      PlayerTitleFont(),
                                      theme::kLabelFormat | DT_END_ELLIPSIS);
                    theme::DrawTextIn(dc, st->title_rect,
                                      st->title_text.c_str(), kVidText,
                                      PlayerTitleFont(),
                                      theme::kLabelFormat | DT_END_ELLIPSIS);
                    if (!st->line_label.empty()) {
                        // 线路标签画在标题后面：先量出标题实际宽度。
                        SIZE sz{};
                        const HGDIOBJ old_font =
                            SelectObject(dc, PlayerTitleFont());
                        GetTextExtentPoint32W(
                            dc, st->title_text.c_str(),
                            static_cast<int>(st->title_text.size()), &sz);
                        SelectObject(dc, old_font);
                        const RECT lr = {st->title_rect.left + sz.cx + 8, 0,
                                         st->title_rect.right - 8,
                                         st->title.bottom};
                        theme::DrawTextIn(
                            dc, lr, (L"线路 " + st->line_label).c_str(),
                            kVidDim, PlayerSmallFont(),
                            theme::kLabelFormat | DT_END_ELLIPSIS);
                    }
                }
                // 切换源按钮已移到下方控制栏（用户要求），标题栏不再画。
                // 关闭（皮肤窗口用皮肤位图，已在上面画过）
                if (!st->skinned) {
                    if (st->hover_id == 1)
                        theme::DrawRoundedBox(dc, st->close_btn, RGB(198, 62, 62),
                                              CLR_INVALID, 4);
                    theme::DrawTextIn(dc, st->close_btn, L"✕",
                                      st->hover_id == 1 ? kVidText : kVidDim,
                                      PlayerSmallFont(), theme::kCenterFormat);
                }
                }  // if (!window_fullscreen)：标题栏绘制结束
                // ---- 控制栏 -------------------------------------------------
                // 原生形态 / web 形态 / 全屏都画这一层自绘控制条；只有 footer
                // 为空（控件被显式隐藏）时才跳过，避免空矩形把图标画到左上角。
                // 全屏例外：video_host 已铺满全窗，父窗画的控制条会被盖住
                // （且画面要铺到窗口底）——全屏由 footer overlay 子窗口画。
                if (!hide && st->footer.bottom > st->footer.top &&
                    !st->window_fullscreen) {
                // 整窗已双缓冲，这里直接画进后台位图即可（不再嵌套一层）。
                theme::FillSolidRect(dc, st->footer, kVidBar);
                theme::FillSolidRect(dc, {st->footer.left, st->footer.top,
                                          st->footer.right, st->footer.top + 1},
                                     kVidBarLine);
                // 圆形播放键
                {
                    const bool hot = st->hover_id == 2;
                    FillEllipseAA(dc, st->play_btn,
                                  hot ? kVidAccentHot : kVidAccent);
                    if (IsPlayingNow(st)) PaintGlyphPause(dc, st->play_btn);
                    else PaintGlyphPlay(dc, st->play_btn);
                }
                // 进度条：轨道 + 已播填充 + 圆形滑块。时长一律走
                // EffectiveDuration（NaN/0 时用 HLS 分段累加值，仍未知则按 0 处理）。
                const double dur = EffectiveDuration(st);
                const double pos = st->dragging_progress
                                       ? (dur > 0.0 ? st->drag_pos : CurrentPosition(st))
                                       : CurrentPosition(st);
                double ratio = dur > 0.0 ? std::min(1.0, std::max(0.0, pos / dur)) : 0.0;
                if (dur <= 0.0 && st->dragging_progress) ratio = st->drag_ratio;
                theme::DrawRoundedBox(dc, st->progress, kVidTrack, CLR_INVALID, 3);
                int thumb_x = st->progress.left;
                const int span = st->progress.right - st->progress.left;
                if (span > 0) {
                    // 已缓冲段（浅色，位于已播填充之后）：显示预加载的
                    // 缓冲到哪了（用户需求「预加载的缓冲要在进度条中看到」）。
                    // 短缓冲在长片上按比例不足 1px → 给最小可见宽度。
                    const int fill_w = static_cast<int>(span * ratio);
                    if (dur > 0.0 && st->buffer_end_sec > pos + 0.5) {
                        const double buffered_ratio = std::min(
                            1.0, std::max(0.0, st->buffer_end_sec / dur));
                        const int buf_w = std::min(
                            span, std::max(static_cast<int>(span * buffered_ratio),
                                           fill_w + kMinBufferedPx));
                        if (buf_w > fill_w) {
                            RECT buf = st->progress;
                            buf.left = st->progress.left + fill_w;
                            buf.right = st->progress.left + buf_w;
                            theme::DrawRoundedBox(dc, buf, kVidBuffered,
                                                  CLR_INVALID, 3);
                        }
                    }
                    if (dur > 0.0 && fill_w > 0) {
                        RECT fill = st->progress;
                        fill.right = fill.left + fill_w;
                        theme::DrawRoundedBox(dc, fill, kVidAccent, CLR_INVALID, 3);
                    }
                    thumb_x = st->progress.left + fill_w;
                }
                const int cy = (st->footer.top + st->footer.bottom) / 2;
                {
                    const int r = (st->hover_id == 5 || st->dragging_progress)
                                      ? 8 : 6;
                    FillEllipseAA(dc, {thumb_x - r, cy - r, thumb_x + r, cy + r},
                                  kVidText);
                }
                // 时间：时长未知显示 --:--（FormatTime 已挡住 NaN）
                std::wstring t = FormatTime(pos) + L" / " +
                                 (dur > 0.0 ? FormatTime(dur) : L"--:--");
                // 不再显示「该线路不支持拖动」：代理流现在通过按起点重启
                // 会话实现跳转，该提示只会误导用户以为拖不了。
                theme::DrawTextIn(dc, st->time_text, t.c_str(), kVidDim,
                                  PlayerSmallFont(), theme::kCenterFormat);
                // 音量按钮 + 滑条
                const bool muted = IsMutedNow(st);
                if (st->hover_id == 3)
                    theme::DrawRoundedBox(dc, st->vol_btn, kVidHot,
                                          CLR_INVALID, 4);
                theme::DrawTextIn(dc, st->vol_btn, muted ? L"静音" : L"音量",
                                  muted ? kVidError
                                        : (st->hover_id == 3 ? kVidText : kVidDim),
                                  PlayerSmallFont(), theme::kCenterFormat);
                theme::DrawRoundedBox(dc, st->vol_slider, kVidTrack,
                                      CLR_INVALID, 3);
                {
                    const double vol = !muted ? st->volume : 0.0;
                    RECT fill = st->vol_slider;
                    fill.right = fill.left + static_cast<LONG>(
                        (fill.right - fill.left) * std::min(1.0, vol));
                    if (fill.right > fill.left)
                        theme::DrawRoundedBox(dc, fill, kVidAccent, CLR_INVALID, 3);
                    const int vx = std::max(fill.right, st->vol_slider.left);
                    FillEllipseAA(dc, {vx - 6, cy - 6, vx + 6, cy + 6}, kVidText);
                }
                // 选集（剧集才有）：显示当前集名，点开列出全部集数。
                if (st->episodes.size() > 1 &&
                    st->episode_btn.right > st->episode_btn.left) {
                    const bool hot = st->hover_id == 8;
                    theme::DrawRoundedBox(dc, st->episode_btn,
                                          hot ? kVidAccentHot : kVidHot,
                                          kVidBarLine, 4);
                    std::wstring label = L"选集";
                    // 当前集：按 URL 匹配，匹配不到就只显示「选集」。
                    for (const auto& ep : st->episodes) {
                        if (st->source_index >= 0 &&
                            st->source_index <
                                static_cast<int>(st->sources.size()) &&
                            ep.url == st->sources[st->source_index].url &&
                            !ep.title.empty()) {
                            label = ep.title;
                            break;
                        }
                    }
                    if (label.size() > 8) label = label.substr(0, 7) + L"…";
                    theme::DrawTextIn(dc, st->episode_btn, label.c_str(),
                                      kVidText, PlayerSmallFont(),
                                      theme::kCenterFormat);
                }
                // 切换源（控制栏内，紧挨全屏键）：按钮直接显示当前线路名，
                // 点击弹菜单列出全部线路名供选择，不再只是循环切下一个。
                if (st->sources.size() > 1 &&
                    st->source_btn.right > st->source_btn.left) {
                    const bool hot = st->hover_id == 7;
                    theme::DrawRoundedBox(dc, st->source_btn,
                                          hot ? kVidAccentHot : kVidHot,
                                          kVidBarLine, 4);
                    std::wstring label = L"切换源";
                    if (st->source_index >= 0 &&
                        st->source_index < static_cast<int>(st->sources.size()) &&
                        !st->sources[st->source_index].name.empty())
                        label = st->sources[st->source_index].name;
                    if (label.size() > 10) label = label.substr(0, 9) + L"…";
                    theme::DrawTextIn(dc, st->source_btn, label.c_str(),
                                      kVidText, PlayerSmallFont(),
                                      theme::kCenterFormat);
                }
                // 全屏 / 还原按钮：必须画在控制栏底色之后（旧代码把它画在标题
                // 栏阶段，随后被这里的 kVidBar 整栏填底盖掉，所以永远看不见）。
                theme::DrawRoundedBox(dc, st->fs_btn,
                                      st->hover_id == 4 ? kVidAccentHot : kVidHot,
                                      kVidBarLine, 4);
                if (st->window_fullscreen)
                    PaintGlyphRestore(dc, st->fs_btn, kVidText);
                else
                    PaintGlyphFullscreen(dc, st->fs_btn, kVidText);
                }   // if (footer 非空)
            }
            // ---- 中央浮层：错误 / 加载中 ------------------------------------
            // 网页兜底接管画面区时不再画「播放失败」浮层。
            if (!st->error_text.empty() && !st->web_mode) {
                const int cx = c.right / 2, cym = c.bottom / 2;
                const RECT box = {cx - 190, cym - 46, cx + 190, cym + 46};
                theme::DrawRoundedBox(dc, box, RGB(30, 22, 24), kVidError, 8);
                theme::DrawTextIn(dc, {box.left + 14, box.top + 8, box.right - 14,
                                       box.top + 30},
                                  L"播放失败", kVidError, PlayerSmallFont(),
                                  theme::kCenterFormat);
                theme::DrawTextIn(dc, {box.left + 14, box.top + 32, box.right - 14,
                                       box.bottom - 8},
                                  st->error_text.c_str(), kVidDim,
                                  PlayerSmallFont(),
                                  DT_CENTER | DT_WORDBREAK | DT_NOPREFIX |
                                      DT_END_ELLIPSIS);
            } else if (st->switching_hint) {
                // 自动换线进行中（用户要求换源也要有提示）。
                const int dots = static_cast<int>((GetTickCount() / 400) % 4);
                const int cx = c.right / 2, cym = c.bottom / 2;
                theme::DrawTextIn(dc, {cx - 170, cym - 16, cx + 170, cym + 16},
                                  (L"正在切换线路…" + std::wstring(dots, L'.'))
                                      .c_str(),
                                  kVidDim, PlayerSmallFont(),
                                  theme::kCenterFormat);
            } else if (st->buffering) {
                // 播放中数据不足（MF WAITING/STALLED）：显示缓冲提示。
                // 以前卡住完全没有提示（2026-11-25 用户反馈）；现在带
                // 百分比（协议代理 poll_buffering 上报前方就绪比例）。
                const int dots = static_cast<int>((GetTickCount() / 400) % 4);
                const int cx = c.right / 2, cym = c.bottom / 2;
                std::wstring text;
                if (st->buffer_percent >= 0)
                    text = L"正在缓冲 " + std::to_wstring(st->buffer_percent) +
                           L"%" + std::wstring(dots, L'…');
                else
                    text = L"正在缓冲" + std::wstring(dots, L'…');
                theme::DrawTextIn(dc, {cx - 150, cym - 16, cx + 150, cym + 16},
                                  text.c_str(),
                                  kVidDim, PlayerSmallFont(),
                                  theme::kCenterFormat);
                // 缓冲进度条：底槽 + 已缓冲比例填充。
                if (st->buffer_percent >= 0) {
                    const RECT bar{cx - 120, cym + 24, cx + 120, cym + 32};
                    theme::DrawRoundedBox(dc, bar, RGB(40, 40, 44), kVidDim, 4);
                    const int fill = (bar.right - bar.left) *
                                     st->buffer_percent / 100;
                    if (fill > 0) {
                        RECT done{bar.left, bar.top, bar.left + fill,
                                  bar.bottom};
                        theme::DrawRoundedBox(dc, done, RGB(90, 160, 255),
                                              kVidDim, 4);
                    }
                }
            } else if (st->hls_running) {
                // HLS 拼接中：显示缓冲百分比（分段拼接完成度）。
                const int pct = st->hls_percent.load();
                const int cx = c.right / 2, cym = c.bottom / 2;
                theme::DrawTextIn(dc, {cx - 150, cym - 16, cx + 150, cym + 16},
                                  (L"正在缓冲 " + std::to_wstring(pct) +
                                   L"%").c_str(),
                                  kVidDim, PlayerSmallFont(),
                                  theme::kCenterFormat);
            } else if (st->download_running) {
                // 带请求头下载落盘中（Referer/鉴权直链 MF 无法直接播放的回退路径）。
                const int cx = c.right / 2, cym = c.bottom / 2;
                theme::DrawTextIn(dc, {cx - 150, cym - 16, cx + 150, cym + 16},
                                  L"正在准备播放…", kVidDim, PlayerSmallFont(),
                                  theme::kCenterFormat);
            } else if (st->resolving) {
                // 正在把「播放页地址」解析成媒体直链（影视仓 parses / 爬虫）。
                const int cx = c.right / 2, cym = c.bottom / 2;
                theme::DrawTextIn(dc, {cx - 170, cym - 16, cx + 170, cym + 16},
                                  L"正在解析播放地址…", kVidDim, PlayerSmallFont(),
                                  theme::kCenterFormat);
            } else if (!st->got_ready) {
                const int dots = static_cast<int>((GetTickCount() / 400) % 4);
                const std::wstring text = L"正在加载" + std::wstring(dots, L'·');
                const int cx = c.right / 2, cym = c.bottom / 2;
                theme::DrawTextIn(dc, {cx - 120, cym - 16, cx + 120, cym + 16},
                                  text.c_str(), kVidDim, PlayerSmallFont(),
                                  theme::kCenterFormat);
            }
            // 后台位图一次性上屏：屏幕只在这里更新一次，避免逐块刷新闪烁。
            if (dc != screen) {
                BitBlt(screen, 0, 0, cw, ch, dc, 0, 0, SRCCOPY);
                SelectObject(dc, back_old);
                DeleteObject(back_bmp);
                DeleteDC(dc);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            if (!st) break;
            TouchInput(st);
            // 选集面板打开时，点在面板外（面板是子窗口，能落到父窗的都在面板外）
            // 只收起面板，不再触发暂停/全屏等画面点击。
            if (st->episode_panel_open) {
                HideEpisodePanel(st);
                return 0;
            }
            const bool from_web = st->web_mouse_down_pending;
            st->web_mouse_down_pending = false;
            st->mouse_from_web = from_web;
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            const int id = HitTestId(st, p);
            {
                char t[220];
                std::snprintf(
                    t, sizeof(t),
                    "CLICK id=%d pt=(%ld,%ld) progress=(%ld,%ld,%ld,%ld) "
                    "footer=(%ld,%ld,%ld,%ld) web=%d",
                    id, p.x, p.y, st->progress.left, st->progress.top,
                    st->progress.right, st->progress.bottom, st->footer.left,
                    st->footer.top, st->footer.right, st->footer.bottom,
                    st->web_mode ? 1 : 0);
                AppendUiLog(t);
            }
            // web 模式没有 MF 后端，但自绘进度条必须照样可拖（用户要求）。
            if (id == 5) {
                SetForegroundWindow(hwnd);
                SetFocus(hwnd);
                st->dragging_progress = true;
                st->last_drag_seek = 0;   // 保证按下这一次一定发出 Seek
                if (!from_web) SetCapture(hwnd);
                // 代理流要重开会话，按下时只更新预览，松手才真正跳一次。
                UpdateDragPos(st, p, !NeedsRestartSeek(st));
                break;
            }
            if (id == 6) {
                st->dragging_volume = true;
                if (!from_web) SetCapture(hwnd);
                UpdateVolume(st, p);
                break;
            }
            if (id) {
                st->pressed_id = id;
                if (!from_web) SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
                break;
            }
            if (PtInRect(&st->content, p)) {
                // 双击画面切换全屏（渲染子窗口已禁用，点击能落到这里）。
                const DWORD now = GetMessageTime();
                const bool double_clicked =
                    st->last_click_time != 0 &&
                    now - st->last_click_time < GetDoubleClickTime();
                if (double_clicked) {
                    // 双击不是「单击暂停」：取消已挂起的切换，且本次抬起不再
                    // 触发暂停（否则双击会「暂停→继续」闪一下）。
                    st->pending_content_toggle = false;
                    st->content_double_clicked = true;
                    KillTimer(hwnd, 3);
                    ToggleFullscreen(st);
                }
                st->last_click_time = now;
            }
            break;
        }
        case WM_LBUTTONUP: {
            if (!st) break;
            st->mouse_from_web = false;
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (st->dragging_progress) {
                st->dragging_progress = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                UpdateDragPos(st, p, false);   // 只更新预览，不在这里再 Seek
                // 松开终跳：一次点击只发一次终跳，时长未知则不 Seek。
                // 代理流在这里重开会话；seek_unsupported 不再作为拦截条件。
                const double dur = EffectiveDuration(st);
                if (dur > 0.0 && std::isfinite(st->drag_pos)) {
                    SeekTo(st, std::min(st->drag_pos, dur));
                } else if (st->web_mode && st->web_host) {
                    // 网页形态没回推 duration 时按比例跳，不能因为宿主拿不到
                    // 时长就完全不动作（否则又是「进度条拖不动」）。
                    st->web_host->SeekRatio(st->drag_ratio);
                    AppendUiLog("SEEK ratio=" +
                                std::to_string(st->drag_ratio) +
                                " mode=web (duration unknown)");
                }
                break;
            }
            if (st->dragging_volume) {
                st->dragging_volume = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                UpdateVolume(st, p);
                break;
            }
            const int id = st->pressed_id;
            st->pressed_id = 0;
            if (id && GetCapture() == hwnd) ReleaseCapture();
            if (id == 1 && PtInRect(&st->close_btn, p)) DestroyWindow(hwnd);
            else if (id == 4 && PtInRect(&st->fs_btn, p)) ToggleFullscreen(st);
            else if (id == 7 && PtInRect(&st->source_btn, p)) ShowSourceMenu(st);
            else if (id == 8 && PtInRect(&st->episode_btn, p)) ShowEpisodePanel(st);
            else if (id == 2 && PtInRect(&st->play_btn, p)) {
                SetPlayingNow(st, !IsPlayingNow(st));
            } else if (id == 3 && PtInRect(&st->vol_btn, p)) {
                ToggleMuteNow(st);
            } else if (id == 0 && PtInRect(&st->content, p)) {
                // 单击画面中间：暂停 / 继续。延后一个双击间隔再执行，避免与
                // 「双击全屏」抢同一次点击（双击时由 WM_LBUTTONDOWN 取消）。
                if (st->content_double_clicked) {
                    st->content_double_clicked = false;
                } else {
                    st->pending_content_toggle = true;
                    SetTimer(hwnd, 3, GetDoubleClickTime(), nullptr);
                }
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        }
        case WM_CAPTURECHANGED:
            // 别处抢走鼠标（例如弹出对话框 / 窗口失活）时结束拖动态，
            // 否则进度条会卡在「一直拖动」而不再跟随真实播放位置。
            if (st) {
                st->dragging_progress = false;
                st->dragging_volume = false;
                st->pressed_id = 0;
            }
            break;
        case WM_MOUSEMOVE: {
            if (!st) break;
            // ★ 唤出/续命统一交给 WM_TIMER 的光标位移轮询。这里若像旧代码那样
            //   无条件 TouchInput，隐藏时几何变化产生的伪 WM_MOUSEMOVE 会在
            //   同一秒把刚隐藏的控制条唤回，形成 2~3 秒一轮的闪烁。
            if (!st->tracking_mouse) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                st->tracking_mouse = true;
            }
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            if (st->dragging_progress) {
                UpdateDragPos(st, p, !NeedsRestartSeek(st));
                break;
            }
            if (st->dragging_volume) { UpdateVolume(st, p); break; }
            const int id = HitTestId(st, p);
            if (id != st->hover_id) {
                st->hover_id = id;
                // 只刷标题栏与控制栏（hover 只影响这两处的按钮），不整窗重绘。
                if (st->title.bottom > st->title.top)
                    InvalidateRect(hwnd, &st->title, FALSE);
                if (st->footer.bottom > st->footer.top)
                    InvalidateRect(hwnd, &st->footer, FALSE);
            }
            break;
        }
        case WM_MOUSELEAVE:
            if (st) {
                st->tracking_mouse = false;
                if (st->hover_id) {
                    st->hover_id = 0;
                    if (st->title.bottom > st->title.top)
                        InvalidateRect(hwnd, &st->title, FALSE);
                    if (st->footer.bottom > st->footer.top)
                        InvalidateRect(hwnd, &st->footer, FALSE);
                }
            }
            break;
        case WM_TIMER:
            if (st && wp == 3) {
                // 单击画面的延迟动作：双击已被取消时这里不会执行。
                KillTimer(hwnd, 3);
                if (st->pending_content_toggle) {
                    st->pending_content_toggle = false;
                    SetPlayingNow(st, !IsPlayingNow(st));
                    AppendUiLog(std::string("CLICK center toggle playing=") +
                                (IsPlayingNow(st) ? "1" : "0"));
                    if (st->footer.bottom > st->footer.top)
                        InvalidateRect(hwnd, &st->footer, FALSE);
                }
                return 0;
            }
            if (st && wp == 2) {
                // 同源重试定时器：与主刷新定时器（id=1）分开，避免互相顶掉。
                KillTimer(hwnd, 2);
                if (st->resolve_retry_pending) {
                    st->resolve_retry_pending = false;
                    AppendUiLog("RETRY reopen source #" +
                                std::to_string(st->source_index + 1));
                    OpenSourceAt(st, st->source_index);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (st) {
                // 观看历史进度（播放列表「视频」栏目续播）：10 秒落盘一次，
                // 关窗时再补一次。写失败/没有 id 时静默忽略。
                if (!st->history_id.empty() &&
                    GetTickCount() - st->last_history_save > 10000) {
                    st->last_history_save = GetTickCount();
                    const double pos = CurrentPosition(st);
                    const double dur = EffectiveDuration(st);
                    UpdateVideoHistoryProgress(
                        st->history_id, st->current_ep,
                        pos > 0.0 ? static_cast<int>(pos * 1000) : 0,
                        dur > 0.0 ? static_cast<int>(dur * 1000) : 0);
                }
                // 隐藏嗅探窗口超时：页面脚本没能自己算出直链 → 显示网页，
                // 退回原来的「内嵌网页播放」形态（不额外提示，行为不变）。
                if (st->web_mode && st->web_resolve_hidden &&
                    GetTickCount() >= st->web_resolve_deadline) {
                    st->web_resolve_hidden = false;
                    if (st->web_host) st->web_host->Resize(st->content);
                    AppendUiLog("WEB reveal after sniff timeout");
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                AdvancePlayClock(st);
                // 视频元数据（DAR）可能晚于首帧到达：轮询到变化时重排渲染窗口，
                // 否则视频会用「比例未知 = 铺满」的旧几何一直拉伸下去。
                if (st->backend) {
                    int vw = 0, vh = 0;
                    if (st->backend->GetVideoSize(&vw, &vh) && vw > 0 && vh > 0 &&
                        (vw != st->video_w || vh != st->video_h)) {
                        st->video_w = vw;
                        st->video_h = vh;
                        LayoutPlayer(st);
                        AppendUiLog("VIDEO aspect=" + std::to_string(vw) + ":" +
                                    std::to_string(vh) + " rect=(" +
                                    std::to_string(st->video_rect.left) + "," +
                                    std::to_string(st->video_rect.top) + "," +
                                    std::to_string(st->video_rect.right) + "," +
                                    std::to_string(st->video_rect.bottom) + ")");
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
                // 全屏自动隐藏控制条：静止 2 秒隐藏，鼠标一动立即回来。
                // ★ 旧实现用 GetForegroundWindow() == hwnd 判定，MF / WebView2
                //   子窗口持有焦点时该判定失效 → 鼠标移动唤不出控件；3 秒阈值
                //   也比用户要的「几秒之内」长。改用「光标下窗口是否属于本窗口」
                //   （WindowFromPoint + IsChild），并保留 GetCursorPos 轮询兜底
                //   —— WebView2 会吞掉父窗的 WM_MOUSEMOVE，不能只靠消息。
                const bool immersive = ImmersiveWindow(st, hwnd);
                POINT cur{};
                const bool has_cur = GetCursorPos(&cur) != FALSE;
                if (has_cur) {
                    // 3px 阈值：光标 1px 抖动不算「移动」，否则隐藏后被反复唤出。
                    const bool moved = !st->cursor_tracked ||
                        std::abs(cur.x - st->last_cursor.x) > 3 ||
                        std::abs(cur.y - st->last_cursor.y) > 3;
                    st->cursor_tracked = true;
                    st->last_cursor = cur;
                    if (moved && immersive) {
                        const HWND under = WindowFromPoint(cur);
                        if (under == hwnd || IsChild(hwnd, under)) {
                            // 隐藏态要求相对 hide_cursor 有 >8px 的真实位移；
                            // 光标没动时绝不因任何伪消息把控制条唤回。
                            const bool real_move = !st->controls_hidden ||
                                std::abs(cur.x - st->hide_cursor.x) > 8 ||
                                std::abs(cur.y - st->hide_cursor.y) > 8;
                            if (real_move) {
                                const bool was_hidden = st->controls_hidden;
                                TouchInput(st);
                                // 真实移动时一并唤出鼠标光标（静止时才藏）。
                                SetCursorHidden(st, false);
                                if (was_hidden)
                                    AppendUiLog("CONTROLS show (cursor moved)");
                            }
                        }
                    }
                }
                if (immersive && !st->controls_hidden &&
                    !st->source_menu_open &&
                    !st->dragging_progress && !st->dragging_volume &&
                    GetTickCount() - st->last_input > 2000) {
                    st->controls_hidden = true;
                    st->hide_cursor = st->last_cursor;
                    // 控制条隐藏时一并藏起鼠标光标（移动立即唤回）。
                    SetCursorHidden(st, true);
                    LayoutPlayer(st);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    AppendUiLog(std::string("CONTROLS hide (idle 2s) ") +
                        (st->window_fullscreen ? "fullscreen" : "maximized"));
                }
                // 进度 / 音量随播放推进刷新：只重绘控制栏，避免 250ms 定时器把
                // 视频画面区也一起刷（那是「整窗闪烁」的另一半来源）。只有中央
                // 浮层（缓冲 / 准备 / 解析 / 加载动画）需要整窗刷新。
                // ★ 沉浸态隐藏控制条后完全不做定时重绘：进度条没在显示，
                //   250ms 一次的整窗 / footer 刷新只会制造周期性闪烁（用户
                //   「隔几秒就会闪烁一次」的另一半来源）。错误/加载等状态
                //   变化本身会主动 InvalidateRect，不依赖这里的定时器。
                if (!st->controls_hidden) {
                    const bool overlay = !st->error_text.empty() || st->hls_running ||
                                         st->download_running || st->resolving ||
                                         st->buffering || st->switching_hint ||
                                         !st->got_ready;
                    if (overlay)
                        InvalidateRect(hwnd, nullptr, FALSE);
                    else if (st->footer.right > st->footer.left &&
                             st->footer.bottom > st->footer.top)
                        InvalidateRect(hwnd, &st->footer, FALSE);
                }
                // ── 缓冲进度轮询（250ms）：代理 poll_buffering 上报「播放
                //    位置前方连续就绪数据 / 15s 目标」。
                //    · buffering 时 → 浮层「正在缓冲 n%」；
                //    · 始终更新 buffer_end_sec → 进度条浅色缓冲段（用户需求：
                //      预加载的缓冲要在进度条中看到）。
                if (st->proto_session) {
                    const int pct =
                        VideoProtocolRegistry::PollBuffering(st->proto_session);
                    // 始终刷新：位置推进的本地兜底要用 pct==0 判断「代理无数据」，
                    // 不能只在 buffering 浮层出现时才记（否则永远是旧值）。
                    st->buffer_percent = pct;
                    // 进度条缓冲段用「前方连续就绪秒数」（poll_buffered）：
                    // 15s 百分比目标在长片上只有几像素，看不出预加载进度。
                    const int buffered_sec =
                        VideoProtocolRegistry::PollBuffered(st->proto_session);
                    if (buffered_sec > 0) {
                        const double pos_now = CurrentPosition(st);
                        const double candidate = pos_now + buffered_sec;
                        // ★ 2026-12-02「缓冲条只进不退」（用户：理论上只能往前，
                        //   不会往后）：
                        //   · 播放推进时 ahead_sec 在 cap 附近有 ±几秒统计噪声，
                        //     叠加 pos 前进会让 end 小幅回退；
                        //   · 暂停/重连瞬间代理可能上报 0，旧代码直接把 end 清零。
                        //   这里只在候选值更大时推进；只有「播放位置越过缓冲末端」
                        //   （seek/重建/数据耗尽）才允许重新起算，避免缓冲条抖动。
                        if (pos_now > st->buffer_end_sec + 1.0) {
                            st->buffer_end_sec = candidate;   // seek/重建后重新起算
                        } else if (candidate > st->buffer_end_sec) {
                            st->buffer_end_sec = candidate;   // 正常推进：只增不减
                        }
                    }
                    // buffered_sec<=0 时保留旧值：瞬时归零不擦掉已画出的缓冲段，
                    // 真正失效由上面的「位置越过末端」或 seek/换源重置处理。
                    // 缓冲段诊断（2s 节流）：确认进度条浅色段的数据来源。
                    {
                        const DWORD tick = GetTickCount();
                        if (tick - st->last_buffer_log_tick > 2000) {
                            st->last_buffer_log_tick = tick;
                            // 代理实际服务分片起点：用于核对「进度条位置 vs
                            // 实际画面位置」（seek 后 MF 回退关键帧的诊断）。
                            const double served_pos =
                                VideoProtocolRegistry::PollServedPos(
                                    st->proto_session);
                            char t[288];
                            std::snprintf(
                                t, sizeof(t),
                                "BUFFER_UI pct=%d ahead_sec=%d "
                                "pos=%.1f end=%.1f dur=%.1f "
                                "raw=%.1f delta=%.2f rawdelta=%.2f "
                                "rej=%d clk=%d served=%.1f",
                                pct, buffered_sec, CurrentPosition(st),
                                st->buffer_end_sec, EffectiveDuration(st),
                                st->last_backend_pos, st->last_backend_delta,
                                st->last_raw_delta, st->rejected_delta_count,
                                st->backend_clock_usable ? 1 : 0, served_pos);
                            AppendUiLog(t);
                        }
                    }
                    // ── 后方分片健康预判（预加载后面的片，发现后面无法
                    //    加载/非常缓慢就预判，直接换源）──正常边播边下前方
                    //    就绪恒 >0；连续 5s 为 0 = 后面的分片拉不上来。
                    //    冷却：刚出画面（片头缓冲期）10s 内、刚 seek/重开
                    //    8s 内不预判——那些时刻前方就绪本来就少（否则片头
                    //    刚出现就被切走）。此时旧源还在播，提前换源即「无缝」。
                    const DWORD now_tick = GetTickCount();
                    if (!st->web_mode && !st->user_paused && st->got_ready &&
                        st->playing && !st->buffering && !st->switching_hint &&
                        !st->dragging_progress &&
                        now_tick - st->ready_tick > 10000 &&
                        now_tick - st->last_seek_tick > 8000 &&
                        st->source_index >= 0 && st->sources.size() > 1 &&
                        st->auto_source_tried + 1 <
                            static_cast<int>(st->sources.size())) {
                        if (pct == 0) {
                            if (++st->ahead_empty_ticks >= 20) {   // 5s
                                st->ahead_empty_ticks = 0;
                                // ★ 2026-12-10：缓冲暂时见底不等于线路坏了。
                                //   旧实现 5s 就直接换源（用户：「不应该上来
                                //   就切换源，应在原有源重新加载，多次不行
                                //   再换」）。先走统一恢复：按当前位置重开
                                //   同一线路；预算耗尽后 AutoRecover 自己会
                                //   投递换源请求。
                                AppendUiLog(
                                    "PREDICT ahead-empty 5s -> reload same "
                                    "source pos=" +
                                    std::to_string(CurrentPosition(st)));
                                AutoRecoverPlayback(st,
                                                    "predict-ahead-empty");
                                InvalidateRect(hwnd, nullptr, FALSE);
                            }
                        } else if (pct > 0) {
                            st->ahead_empty_ticks = 0;
                        }
                    } else {
                        st->ahead_empty_ticks = 0;
                    }
                } else {
                    st->buffer_percent = -1;
                    st->buffer_end_sec = 0.0;
                    st->ahead_empty_ticks = 0;
                }
                // ── 缓冲超时自动恢复（250ms 轮询）：MF WAITING 后 10s 没有
                //    PLAYING 恢复 → 原地重开续播，预算耗尽自动换源。
                //    ★ 用户主动暂停期间不判超时（暂停本来就「没有新数据」）。
                if (st->buffering && !st->web_mode && !st->user_paused &&
                    GetTickCount() - st->buffering_tick > 10000) {
                    AppendUiLog("BUFFERING timeout pos=" +
                                std::to_string(CurrentPosition(st)));
                    st->buffering = false;
                    AutoRecoverPlayback(st, "buffer-timeout");
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                // ── HLS WebView2+hls.js 起播超时（25s 仍在缓冲且页面没报致命
                //    错误，例如脚本异常/资源卡住）→ 自动换下一条线路，避免永远
                //    停在「正在缓冲」。
                if (st->hls_web_mode && st->buffering && !st->user_paused &&
                    GetTickCount() - st->buffering_tick > 30000) {
                    AppendUiLog("HLSWEB stall 30s pos=" +
                                std::to_string(CurrentPosition(st)));
                    st->buffering = false;
                    st->switching_hint = false;
                    const double expect =
                        st->switch_expect_dur > 0.0 ? st->switch_expect_dur
                                                    : EffectiveDuration(st);
                    const int next = PickNextSource(st, expect);
                    if (st->sources.size() > 1 && next >= 0 &&
                        next != st->source_index &&
                        st->auto_source_tried + 1 <
                            static_cast<int>(st->sources.size())) {
                        ++st->auto_source_tried;
                        st->switch_expect_dur = expect;
                        st->switch_manual = false;
                        st->switching_hint = true;
                        AppendUiLog("HLSWEB auto next line #" +
                                    std::to_string(next + 1));
                        OpenSourceAt(st, next);
                    } else {
                        if (st->hls_web) { st->hls_web->Stop(); st->hls_web.reset(); }
                        st->web_host.reset();
                        st->hls_web_mode = false;
                        st->web_mode = false;
                        st->playing = false;
                        st->error_text =
                            L"这条 HLS 线路加载超时，请点标题栏「切换源」换一条线路。";
                        LayoutPlayer(st);
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                // ── 自动换源时长校验（用户要求「切换的源时间总长要跟当前
                //    视频基本一致，否则有可能不是」）：新源时长首次可得时与
                //    换源前记录的时长比对，差 >5% 且 >60s → 不是同一内容 →
                //    继续自动换下一条（受 auto_source_tried 预算限制）。
                if (st->switch_expect_dur > 0.0 && !st->switch_manual &&
                    !st->web_mode) {
                    const double new_dur = EffectiveDuration(st);
                    if (new_dur > 0.0) {
                        const double expect = st->switch_expect_dur;
                        st->switch_expect_dur = 0.0;   // 只校验一次
                        const double diff = std::fabs(new_dur - expect);
                        const bool mismatch =
                            diff > 60.0 && diff > expect * 0.05;
                        if (mismatch) {
                            AppendUiLog(
                                "SOURCE dur mismatch expect=" +
                                std::to_string(expect) + " got=" +
                                std::to_string(new_dur) + " -> next source");
                            if (st->sources.size() > 1 && st->source_index >= 0 &&
                                st->auto_source_tried + 1 <
                                    static_cast<int>(st->sources.size()) &&
                                GetTickCount() - st->last_switch_tick >=
                                    12000) {
                                st->last_switch_tick = GetTickCount();
                                ++st->auto_source_tried;
                                // 选优：其余候选中时长匹配且速度最快的。
                                const int next = PickNextSource(st, expect);
                                if (next >= 0 && next != st->source_index) {
                                    st->switch_expect_dur = expect;  // 继续校验
                                    st->switch_manual = false;
                                    st->switching_hint = true;
                                    AppendUiLog(
                                        "AUTO next source on dur mismatch #" +
                                        std::to_string(next + 1) + " " +
                                        core::WideToUtf8(
                                            st->sources[next].name));
                                    OpenSourceAt(st, next);
                                    InvalidateRect(hwnd, nullptr, FALSE);
                                }
                            }
                        }
                    }
                }
            }
            break;
        case WM_KEYDOWN: {
            if (!st) break;
            TouchInput(st);
            if (wp == VK_SPACE) {
                SetPlayingNow(st, !IsPlayingNow(st));
                if (st->footer.bottom > st->footer.top)
                    InvalidateRect(hwnd, &st->footer, FALSE);
            } else if (wp == VK_ESCAPE && st->window_fullscreen) {
                ToggleFullscreen(st);
            } else if (wp == VK_RIGHT) {
                const double dur = EffectiveDuration(st);
                if (dur > 0.0)
                    SeekTo(st, std::min(dur, CurrentPosition(st) + 10.0));
            } else if (wp == VK_LEFT) {
                SeekTo(st, std::max(0.0, CurrentPosition(st) - 10.0));
            }
            break;
        }
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
    return 0;
}

// ------------------------------------------------------------ HLS（m3u8）支持
// Media Foundation 在 Windows 10 1803+ 已移除内置 HLS 源，m3u8 直链无法直接
// 交给 MF 播放。这里把点播 m3u8 的全部分段后台拼接成本地 .ts 临时文件，再用
// MF 打开（MF 仍支持 MPEG-TS 字节流）。直播流（无限列表）不支持。

// 是否是可直接交给 MF/拼接器的媒体直链（否则多半是网页分享页，
// 需要影视仓的「解析接口 / spider」才能拿到真实地址）。
bool LooksPlayableMediaUrl(const std::wstring& url) {
    std::wstring lower = url;
    for (auto& ch : lower)
        ch = static_cast<wchar_t>(std::towlower(ch));
    // .mpd(DASH) / .m3u,.txt(直播列表) 也是「地址」而非网页：插件缺失时
    // 应走 MF 直连并明确报错，而不是被当成网页去跑一遍解析爬虫。
    static const wchar_t* kExts[] = {L".m3u8", L".mp4", L".flv", L".mkv",
                                     L".m4v", L".mov", L".webm", L".ts",
                                     L".mp3", L".aac", L".m4a",
                                     L".mpd", L".m3u", L".txt"};
    for (const wchar_t* ext : kExts)
        if (lower.find(ext) != std::wstring::npos) return true;
    return false;
}

bool LooksLikeHlsUrl(const std::wstring& url) {
    std::wstring lower = url;
    for (auto& ch : lower)
        ch = static_cast<wchar_t>(std::towlower(ch));
    return lower.find(L".m3u8") != std::wstring::npos;
}

// 相对段名补全成绝对地址（基于 m3u8 的 URL）。
std::string JoinSegmentUrl(const std::string& base, const std::string& ref) {
    if (ref.rfind("http://", 0) == 0 || ref.rfind("https://", 0) == 0) return ref;
    const std::string b = base;
    const size_t scheme_end = b.find("://");
    if (scheme_end == std::string::npos) return ref;
    if (!ref.empty() && ref[0] == '/') {
        const size_t host_start = scheme_end + 3;
        const size_t slash = b.find('/', host_start);
        return slash == std::string::npos ? b + ref : b.substr(0, slash) + ref;
    }
    size_t slash = b.rfind('/');
    if (slash == std::string::npos || slash < scheme_end + 3) return ref;
    return b.substr(0, slash + 1) + ref;
}

// 后台线程：解析 m3u8（支持一层主列表嵌套）、顺序拼接 ts 分段、按段数回报进度。
void HlsWorkerProc(std::shared_ptr<HlsShared> shared, HWND hwnd,
                   std::wstring url, std::map<std::string, std::string> headers) {
    std::wstring final_path;
    std::string error;
    try {
        musicfree::NetworkConfig cfg;
        for (const auto& h : headers)
            if (h.first == "User-Agent" || h.first == "user-agent")
                cfg.user_agent = core::Utf8ToWide(h.second);
        std::string playlist = musicfree::DownloadText(core::WideToUtf8(url), cfg,
                                                       {});
        if (playlist.find("#EXTM3U") == std::string::npos)
            throw std::runtime_error("不是有效的 m3u8 内容");
        // 主播放列表：取第一个子 m3u8 再解析一层。
        if (playlist.find("#EXT-X-STREAM-INF") != std::string::npos) {
            std::string child;
            bool take_next = false;
            std::stringstream ss(playlist);
            std::string ln;
            while (std::getline(ss, ln)) {
                while (!ln.empty() && (ln.back() == '\r' || ln.back() == '\n'))
                    ln.pop_back();
                if (ln.empty()) continue;
                if (take_next) { child = ln; break; }
                if (ln.rfind("#EXT-X-STREAM-INF", 0) == 0) take_next = true;
            }
            if (child.empty()) throw std::runtime_error("m3u8 主列表没有子列表");
            playlist = musicfree::DownloadText(JoinSegmentUrl(
                core::WideToUtf8(url), child), cfg, {});
        }
        // 媒体播放列表：收集段地址，同时抓 #EXT-X-KEY（AES-128 加密信息）。
        std::vector<std::string> segs;
        // 每段时长（#EXTINF）：用于「分段就绪即播」时把各 part 的播放进度
        // 换算成整片视频里的绝对时间。
        std::vector<double> seg_durations;
        double pending_duration = 0.0;
        std::string key_uri;
        std::uint8_t key_iv[16] = {};
        bool key_iv_explicit = false;
        std::stringstream ss(playlist);
        std::string ln;
        while (std::getline(ss, ln)) {
            while (!ln.empty() && (ln.back() == '\r' || ln.back() == '\n'))
                ln.pop_back();
            if (ln.empty()) continue;
            if (ln.rfind("#EXTINF:", 0) == 0) {
                // #EXTINF:<秒数>,可选标题
                const size_t comma = ln.find(',');
                const std::string num = ln.substr(
                    8, comma == std::string::npos ? std::string::npos : comma - 8);
                try {
                    pending_duration = std::stod(num);
                } catch (...) {
                    pending_duration = 0.0;
                }
                continue;
            }
            if (ln.rfind("#EXT-X-KEY:", 0) == 0) {
                if (ln.find("METHOD=AES-128") != std::string::npos) {
                    const size_t up = ln.find("URI=\"");
                    if (up != std::string::npos) {
                        const size_t ue = ln.find('"', up + 5);
                        if (ue != std::string::npos)
                            key_uri = ln.substr(up + 5, ue - up - 5);
                    }
                    const size_t ivp = ln.find("IV=0x");
                    if (ivp != std::string::npos && ivp + 5 + 32 <= ln.size()) {
                        for (int b = 0; b < 16; ++b) {
                            const std::string byte_hex = ln.substr(
                                ivp + 5 + b * 2, 2);
                            key_iv[b] = static_cast<std::uint8_t>(
                                std::strtoul(byte_hex.c_str(), nullptr, 16));
                        }
                        key_iv_explicit = true;
                    }
                }
                continue;
            }
            if (ln[0] == '#') continue;
            segs.push_back(JoinSegmentUrl(core::WideToUtf8(url), ln));
            seg_durations.push_back(pending_duration);
            pending_duration = 0.0;
        }
        if (segs.empty()) throw std::runtime_error("m3u8 里没有可用的分段");
        // 各段 #EXTINF 之和 = 整片时长。MF 播拼接出来的 ts 时 GetDuration()
        // 常常返回 NaN，没有这个 hint 进度条就永远拖不动、时间显示成 -14:-8。
        // 线程不能直接碰 PlayerState，写进 HlsShared 并通过 hwnd 回传主线程。
        double total_duration = 0.0;
        for (double d : seg_durations)
            if (std::isfinite(d) && d > 0.0) total_duration += d;
        if (total_duration > 0.0) {
            if (shared) shared->total_duration.store(total_duration);
            PostMessageW(hwnd, WM_USER + 10,
                         static_cast<WPARAM>(total_duration * 1000.0), 0);
        }
        // 下载解密 key（16 字节）。
        std::vector<std::uint8_t> aes_key;
        if (!key_uri.empty()) {
            const std::string key_url = JoinSegmentUrl(core::WideToUtf8(url), key_uri);
            aes_key = musicfree::DownloadBinary(key_url, cfg, {});
            if (aes_key.size() != 16)
                throw std::runtime_error("解密 key 获取失败（HLS AES-128）");
            if (!key_iv_explicit) {
                // 缺省 IV = 媒体序列号（16 字节大端；这里序列号按 0 处理，
                // 绝大多数点播源都显式给出 IV）。
                std::memset(key_iv, 0, sizeof(key_iv));
            }
        }

        wchar_t temp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, temp);
        const std::filesystem::path dir =
            std::filesystem::path(temp) / L"TTPlayerHLS";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        // 文件名由源 url 哈希决定：同一地址复用已完成的拼接结果。
        std::uint64_t h = 1469598103934665603ULL;
        for (unsigned char ch : core::WideToUtf8(url)) {
            h ^= ch; h *= 1099511628211ULL;
        }
        char name[32];
        std::snprintf(name, sizeof(name), "%016llx.ts",
                      static_cast<unsigned long long>(h));
        const std::filesystem::path out = dir / name;
        final_path = out.wstring();
        if (std::filesystem::exists(out, ec) &&
            std::filesystem::file_size(out, ec) > 0) {
            PostMessageW(hwnd, WM_USER + 6, 100,
                         reinterpret_cast<LPARAM>(new std::wstring(out.wstring())));
            return;
        }
        std::ofstream file(out, std::ios::binary | std::ios::trunc);
        if (!file) throw std::runtime_error("无法创建临时拼接文件");
        // ---- 分段并行下载（影视仓秒进的另一半：并发拉取，不是串行排队）----
        // 以前是一段一段顺序下载：N 段 = N 次往返累加，20~30s 全花在等网络。
        // 现在固定数量的 worker 抢同一个下标，写盘仍按段序（TS 必须顺序拼接）。
        const size_t total = segs.size();
        const int kWorkers = std::max<int>(
            1, std::min<int>(6, static_cast<int>(total)));
        std::vector<std::vector<std::uint8_t>> buffers(total);
        std::vector<char> ready(total, 0);
        std::mutex ready_mtx;
        std::atomic<size_t> next_index{0};
        std::atomic<bool> failed{false};
        std::string worker_error;
        std::mutex err_mtx;
        auto worker = [&]() {
            while (!failed.load()) {
                if (shared->cancel) { failed.store(true); break; }
                const size_t i = next_index.fetch_add(1);
                if (i >= total) break;
                try {
                    auto data = musicfree::DownloadBinary(segs[i], cfg, {});
                    if (data.empty()) throw std::runtime_error("分段下载失败");
                    std::vector<std::uint8_t> plain;
                    if (!aes_key.empty()) {
                        if (!AesCbcDecrypt128(aes_key, key_iv, data, plain))
                            throw std::runtime_error("分段解密失败（HLS AES-128）");
                    } else {
                        plain = std::move(data);
                    }
                    // 明文 TS 首字节必须是 0x47（sync）；否则说明源不是可拼接的 TS
                    // （例如 fMP4/CMAF 分片），MF 无法用这种方式播放。
                    if (plain.empty() || plain[0] != 0x47)
                        throw std::runtime_error(
                            "该视频源不是可拼接的 TS 格式（可能是 fMP4），暂不支持");
                    buffers[i] = std::move(plain);
                    {
                        std::lock_guard<std::mutex> lk(ready_mtx);
                        ready[i] = 1;
                    }
                } catch (const std::exception& e) {
                    std::lock_guard<std::mutex> lk(err_mtx);
                    if (worker_error.empty()) worker_error = e.what();
                    failed.store(true);
                    break;
                }
            }
        };
        std::vector<std::thread> workers;
        workers.reserve(kWorkers);
        for (int w = 0; w < kWorkers; ++w) workers.emplace_back(worker);
        int done = 0;
        for (size_t i = 0; i < total; ++i) {
            // 等第 i 段就绪（worker 是乱序完成的，写盘必须按段序）。
            for (;;) {
                {
                    std::lock_guard<std::mutex> lk(ready_mtx);
                    if (ready[i]) break;
                }
                if (failed.load()) break;
                if (shared->cancel) { failed.store(true); break; }
                Sleep(8);
            }
            if (failed.load()) break;
            file.write(reinterpret_cast<const char*>(buffers[i].data()),
                       static_cast<std::streamsize>(buffers[i].size()));
            ++done;
            PostMessageW(hwnd, WM_USER + 5, done * 100 / (int)total, 0);
        }
        for (auto& t : workers) t.join();
        if (failed.load()) {
            std::lock_guard<std::mutex> lk(err_mtx);
            if (!worker_error.empty()) throw std::runtime_error(worker_error);
            throw std::runtime_error("已取消");
        }
        file.flush();
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = "拼接失败";
    }
    if (!error.empty()) {
        PostMessageW(hwnd, WM_USER + 4, 0,
                     reinterpret_cast<LPARAM>(_strdup(error.c_str())));
        return;
    }
    PostMessageW(hwnd, WM_USER + 6, 100,
                 reinterpret_cast<LPARAM>(new std::wstring(final_path)));
}

void StartHlsConcat(PlayerState* st, const VideoPlayerSource& src) {
    if (!st) return;
    st->hls_running = true;
    st->hls_percent = 0;
    // 拼接期间 MF 还没用上渲染子窗口，先把它藏起来：子窗口永远盖在父窗之上，
    // 它一挡着，父窗的「正在缓冲 n%」浮层就看不见（用户只看到一片白）。
    if (st->video_host) ShowWindow(st->video_host, SW_HIDE);
    st->hls_shared = std::make_shared<HlsShared>();
    const HWND hwnd = st->hwnd;
    std::thread([shared = st->hls_shared, hwnd, src,
                 headers = st->open_headers]() {
        try {
            HlsWorkerProc(shared, hwnd, src.url, headers);
        } catch (const std::exception& e) {
            AppendUiLog(std::string("EXC hls concat: ") + e.what());
            PostMessageW(hwnd, WM_USER + 4, 0,
                         reinterpret_cast<LPARAM>(_strdup(
                             ("HLS 拼接异常: " + std::string(e.what())).c_str())));
        } catch (...) {
            AppendUiLog("EXC hls concat: unknown");
            PostMessageW(hwnd, WM_USER + 4, 0,
                         reinterpret_cast<LPARAM>(_strdup("HLS 拼接异常")));
        }
    }).detach();
    InvalidateRect(st->hwnd, nullptr, FALSE);
}

void SwitchSource(PlayerState* st);

// 关闭协议插件会话（换线路 / 关窗时调用）。
// ★ 2026-11-27 P1：这里**不能**再同步调用 VideoProtocolRegistry::Close。
//   HLS 的 VPClose 会串行 join 8 个下载 worker，其中任意一个或多个可能正卡在
//   HttpGet() 里等网络；UI 线程 join 它们就表现为整个播放器无响应（真机日志
//   停在 "SOURCE resume ... -> 5"，之后没有 PROTO / PLAYBACK open）。
//   现在改成：UI 只置 cancelled 并交出 proto_session 引用；真正的 Close 交给
//   轮询线程在确认退出后执行（会话由轮询线程独占，避免双重 Close / 悬空读）。
void CloseProtocolSession(PlayerState* st) {
    if (!st) return;
    if (st->proto_cancel) {
        st->proto_cancel->cancelled = true;
        st->proto_cancel.reset();
    }
    if (st->proto_session) {
        AppendUiLog(std::string("PROTO close dispatched (async) session=") +
                    std::to_string(reinterpret_cast<uintptr_t>(st->proto_session)));
        st->proto_session = nullptr;   // 监控线程稍后关闭，UI 不再触碰
    }
}

// 关闭未被 StartProtocolPlayback 接管的临时协议会话（如 WEB 解析出远端 m3u8
// 后另开的 HLS 会话、播放打开失败时的清理）。同样必须异步，理由同上。
void CloseProtocolSessionDetached(ProtocolSession*& session, const char* tag) {
    if (!session) return;
    ProtocolSession* doomed = session;
    session = nullptr;
    AppendUiLog(std::string("PROTO close detached (") + (tag ? tag : "temp") +
                ") session=" + std::to_string(reinterpret_cast<uintptr_t>(doomed)));
    std::thread([doomed]() mutable {
        // Close 内部已逐层 catch；这里再兜一层，保证线程绝不 terminate。
        try {
            VideoProtocolRegistry::Close(doomed);
        } catch (const std::exception& e) {
            AppendUiLog(std::string("EXC protocol close: ") + e.what());
        } catch (...) {
            AppendUiLog("EXC protocol close: unknown");
        }
    }).detach();
}

// 把影视仓配置里的 parses 序列化成协议插件 options（UTF-16 JSON 字符串）。
// DLL 只认 C ABI，拿不到主程序的 std::vector<VideoParse>，用 JSON 传递。
std::wstring BuildProtocolOptions(const PlayerState* st) {
    nlohmann::json root;
    root["parses"] = nlohmann::json::array();
    for (const auto& p : st->parses) {
        if (p.url.empty() || p.type == 0) continue;  // type 0=嗅探，需要 WebView
        nlohmann::json e;
        e["name"] = p.name;
        e["url"] = p.url;
        e["type"] = p.type;
        root["parses"].push_back(std::move(e));
    }
    // 播放地址的内联请求头（Referer/Cookie/Origin…）：MEDIA 中转插件按原样带给上游。
    // 网页/HLS 插件只用 user_agent/referer，不认识这个字段也无害。
    if (!st->open_headers.empty()) {
        nlohmann::json headers = nlohmann::json::object();
        for (const auto& kv : st->open_headers)
            if (!kv.first.empty() && !kv.second.empty())
                headers[kv.first] = kv.second;
        root["headers"] = std::move(headers);
    }
    return core::Utf8ToWide(root.dump());
}

// 内置默认解析接口兜底（影视仓 parses 段）。
// 影视仓配置普遍不带 parses 段，导致优酷/腾讯/哔哩哔哩等官方网页线路「播放页
// → 媒体直链」这一步无人处理而失败（日志里就是「配置解析接口(parses): 0 个」）。
// 主程序在配置未提供 parses 时，自动启用一份可编辑的默认解析接口：
//   1) 优先读 <exe>\video\protocols\builtin_parses.json（数组，元素 {name,type,url}），
//      用户可随时换成自己可用的解析接口，无需重新编译；
//   2) 文件缺失/损坏/为空 → 退回编译期内置表（当前为空，行为等同「无内置解析接口」）。
// WEB 协议插件（经 options 传 parses）与主程序兜底 ResolveVideoUrl 都复用 st->parses，
// 这里在入口一次性注入，全链路解析路径自动受益。
std::vector<VideoParse> LoadBuiltinParses() {
    std::vector<VideoParse> out;

    // ---- ① 优先从可编辑 JSON 加载（推荐：用户自行维护可用解析接口）----
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
        std::wstring p(exe);
        const size_t s = p.find_last_of(L"\\/");
        if (s != std::wstring::npos)
            p = p.substr(0, s) + L"\\video\\protocols\\builtin_parses.json";
        std::error_code ec;
        if (std::filesystem::exists(p, ec)) {
            std::ifstream f(p, std::ios::binary);
            if (f) {
                std::stringstream ss; ss << f.rdbuf();
                try {
                    auto root = nlohmann::json::parse(ss.str());
                    if (root.is_array()) {
                        for (const auto& e : root) {
                            if (!e.is_object()) continue;
                            VideoParse vp;
                            if (e.contains("name") && e["name"].is_string())
                                vp.name = e["name"].get<std::string>();
                            if (e.contains("type") && e["type"].is_number())
                                vp.type = e["type"].get<int>();
                            if (e.contains("url") && e["url"].is_string())
                                vp.url = e["url"].get<std::string>();
                            // type 0=嗅探（需 WebView，本程序无法处理），跳过。
                            if (!vp.url.empty() && vp.type != 0)
                                out.push_back(std::move(vp));
                        }
                    }
                } catch (...) {}
            }
        }
    }

    // ---- ② 文件为空/缺失 → 退回编译期内置（默认空表，可在此源码补）----
    if (out.empty()) {
        // 示例（取消注释并替换成你验证过可用的解析接口）：
        //   VideoParse p;
        //   p.name = "示例解析"; p.type = 2; p.url = "https://你的解析接口/?url=";
        //   out.push_back(p);
    }
    return out;
}

// 协议会话统一开播：HLS（m3u8 → 本地 TS 代理）与 WEB（网页播放地址 →
// 真实直链代理）共用这条路径，差别只是解析阶段的浮层文案。
bool StartProtocolPlayback(PlayerState* st, ProtocolSession* session,
                           const std::wstring& media_url) {
    const bool web_phase =
        st->source_index >= 0 &&
        st->source_index < static_cast<int>(st->sources.size()) &&
        !LooksPlayableMediaUrl(st->sources[st->source_index].url) &&
        !LooksLikeHlsUrl(st->sources[st->source_index].url);
    st->proto_session = session;
    st->hls_direct = false;
    st->resolving = web_phase;
    st->hls_running = !web_phase;
    if (!web_phase) st->hls_percent = 0;
    st->seek_unsupported = false;
    // 记下代理给出的 media URL：拖动进度条时用它构造 /s/<秒>/stream.ts
    // 重开会话（NeedsRestartSeek / RestartProxyAt）。
    st->protocol_media_url = media_url;
    ResetPlayClock(st, 0.0);
    st->error_retried = false;
    st->error_retry_count = 0;
    st->opened_ok = st->backend &&
                    st->backend->Open(st->video_host, media_url, {});
    AppendUiLog("PLAYBACK protocol open ok=" +
                std::string(st->opened_ok ? "1" : "0") + " media=" +
                RedactUrl(core::WideToUtf8(media_url)).substr(0, 160));
    if (!st->opened_ok) {
        st->resolving = false;
        st->hls_running = false;
        st->proto_session = nullptr;
        return false;
    }
    st->backend->Play();
    // ★ 2026-11-10 实测删除「后台 RANGE probe」：这是「播放约 8 秒后
    //   弹出播放失败（解码或网络错误）」的元凶。
    //   player_ui.log: 19:47:12 Open → 19:47:17 RANGE probe status=200 →
    //   19:47:20 用户关窗（正好 00:08）。对 chunked 代理（sizes_ok=false）
    //   这个带 Range 的请求拿不到 206，代理仍按 ServeChunked 输出**整条无限
    //   流**；探测线程一路读下去，抢占 DownloadLoop 的分片下载，并把
    //   served_index 重置回首片，MF 主连接被饿死 → ERROR。
    //   seek_unsupported 早已降级为纯诊断（拖动改走按起点重启会话），
    //   这个探测现在没有任何用途，只留下破坏性，故整块移除。
    AppendUiLog("PLAYBACK protocol ready (range probe disabled)");
    // 监控线程只持 weak_ptr 取消标记与 hwnd，不碰 PlayerState 裸指针。
    // ★ 2026-11-27 P1：本线程现在是协议会话的唯一所有者。无论因换源取消、
    //   播放结束还是错误退出，都由这里调用 VideoProtocolRegistry::Close，
    //   UI 线程绝不 join HLS 下载线程（详见 CloseProtocolSession 注释）。
    st->proto_cancel = std::make_shared<ProtoCancel>();
    std::weak_ptr<ProtoCancel> weak = st->proto_cancel;
    const HWND hwnd = st->hwnd;
    std::thread([weak, hwnd, session]() {
      try {
        bool session_released_to_ui = false;
        for (;;) {
            Sleep(250);
            auto alive = weak.lock();
            if (!alive || alive->cancelled) break;
            std::wstring err;
            const int state = VideoProtocolRegistry::Poll(session, &err);
            if (state == VP_POLL_END) {
                PostMessageW(hwnd, WM_USER + 3, 0, 0);
                session_released_to_ui = true;
                break;
            }
            if (state == VP_POLL_ERROR) {
                PostMessageW(hwnd, WM_USER + 9, 0,
                             reinterpret_cast<LPARAM>(_strdup(
                                 core::WideToUtf8(err).c_str())));
                session_released_to_ui = true;
                break;
            }
        }
        if (session_released_to_ui) {
            // END/ERROR 先通知 UI。WM_USER+20 到达时 UI 会交还 proto_session
            // 引用并置 cancelled；monitor 等到那一刻再 Close，避免 UI 定时器
            // 在消息处理间隙读到已释放的 session。
            // 若窗口已经销毁（PostMessage 失败），没有 UI 会再碰它，直接收掉。
            if (!PostMessageW(hwnd, WM_USER + 20, 0,
                              reinterpret_cast<LPARAM>(session))) {
                session_released_to_ui = false;
            } else {
                for (;;) {
                    auto alive = weak.lock();
                    if (!alive || alive->cancelled || !IsWindow(hwnd)) break;
                    Sleep(250);
                }
            }
        }
        ProtocolSession* doomed = session;
        VideoProtocolRegistry::Close(doomed);
      } catch (const std::exception& e) {
        AppendUiLog(std::string("EXC protocol monitor: ") + e.what());
        // 异常时也要把会话收掉，不能把播放器留在「卡住」状态。
        ProtocolSession* doomed = session;
        VideoProtocolRegistry::Close(doomed);
        PostMessageW(hwnd, WM_USER + 9, 0,
                     reinterpret_cast<LPARAM>(_strdup(
                         ("协议监控异常: " + std::string(e.what())).c_str())));
      } catch (...) {
        AppendUiLog("EXC protocol monitor: unknown");
        ProtocolSession* doomed = session;
        VideoProtocolRegistry::Close(doomed);
        PostMessageW(hwnd, WM_USER + 9, 0,
                     reinterpret_cast<LPARAM>(_strdup("协议监控异常")));
      }
    }).detach();
    InvalidateRect(st->hwnd, nullptr, FALSE);
    return true;
}

// 切到下一条线路并重新打开（保留给键盘/其它调用；控制栏按钮已改走菜单）。
void SwitchSource(PlayerState* st) {
    if (!st || st->sources.size() < 2) return;
    st->auto_source_tried = 0;   // 用户手动换线：重置自动兜底计数
    st->same_src_retry_index = -1;
    st->resolve_retry_pending = false;
    st->switch_expect_dur = 0.0;  // 手动选线不做时长校验
    st->switch_manual = true;
    const int next = (st->source_index + 1) %
                     static_cast<int>(st->sources.size());
    OpenSourceAt(st, next);
}

// 控制栏「切换源」：列出全部线路名，当前线路打勾，点哪条直接切哪条。
// 用户要求「可以选择不同名字的源」——旧的循环切换看不到名字也选不了指定线路。
void ShowSourceMenu(PlayerState* st) {
    if (!st || !st->hwnd || st->sources.size() < 2) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    for (std::size_t i = 0; i < st->sources.size(); ++i) {
        std::wstring label = st->sources[i].name.empty()
            ? L"线路 " + std::to_wstring(i + 1)
            : st->sources[i].name;
        if (label.size() > 48) label = label.substr(0, 47) + L"…";
        UINT flags = MF_STRING | MF_ENABLED;
        if (static_cast<int>(i) == st->source_index) flags |= MF_CHECKED;
        AppendMenuW(menu, flags, static_cast<UINT_PTR>(i + 1), label.c_str());
    }
    POINT pt{st->source_btn.left, st->source_btn.top};
    ClientToScreen(st->hwnd, &pt);
    TouchInput(st);
    st->source_menu_open = true;
    const int cmd = static_cast<int>(TrackPopupMenu(
        menu, TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD | TPM_NONOTIFY,
        pt.x, pt.y, 0, st->hwnd, nullptr));
    st->source_menu_open = false;
    DestroyMenu(menu);
    if (cmd > 0 && cmd <= static_cast<int>(st->sources.size())) {
        const int index = cmd - 1;
        if (index != st->source_index) {
            AppendUiLog("SOURCE menu pick=" + std::to_string(index) +
                        " name=" + core::WideToUtf8(
                            st->sources[index].name));
            st->auto_source_tried = 0;   // 用户手动选线：重置自动兜底计数
            st->same_src_retry_index = -1;
            st->resolve_retry_pending = false;
            st->switch_expect_dur = 0.0;  // 手动选线不做时长校验
            st->switch_manual = true;
            OpenSourceAt(st, index);
        }
    }
}

// 控制栏「选集」：列出整部剧的集数，选中后**在同一个播放窗内**切集。
// 以前切换到新一集只能回音乐窗的「剧集」再点一次；电影只有切换源，剧集
// 在播放窗里没有任何换集入口。
void SwitchToEpisode(PlayerState* st, std::size_t index) {
    if (!st || index >= st->episodes.size()) return;
    // 拷贝一份：ShowVideoPlayer 复用同一窗口时会整体覆盖 st->episodes。
    const VideoPlayerEpisode ep = st->episodes[index];
    if (ep.url.empty()) return;
    AppendUiLog("EPISODE pick=" + std::to_string(index) + " name=" +
                core::WideToUtf8(ep.title));
    const std::wstring history_id = st->history_id;
    ShowVideoPlayer(
        st->hwnd, ep.url, st->base_title, ep.line, st->browser_skin,
        st->open_headers, ep.sources.empty() ? st->sources : ep.sources,
        st->parses, st->player_url, st->player_base_url, st->episodes,
        0, history_id);
    // 换集后进度从 0 开始：立即落盘，避免历史里仍是上一集的位置。
    if (!history_id.empty())
        UpdateVideoHistoryProgress(history_id, static_cast<int>(index), 0, 0);
}

void ShowEpisodePanel(PlayerState* st) {
    if (!st || !st->hwnd || st->episodes.size() < 2) return;
    // 再点一次「选集」= 收起（与切换源菜单的交互一致）。
    if (st->episode_panel_open) {
        HideEpisodePanel(st);
        return;
    }
    if (!EnsureEpisodePanel(st) || !st->episode_list) {
        AppendUiLog("EPISODE panel create FAIL");
        return;
    }
    HWND list = st->episode_list;
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    SendMessageW(list, LB_RESETCONTENT, 0, 0);
    const int current = EpisodeCurrentIndex(st);
    // ★ 2026-12-20：只显示当前线路（源）的集数，并按播放地址去重。历史里
    //   可能存了多线路铺平的 episodes（同一集出现多次），播放页选集面板
    //   必须像音乐窗右侧一样按当前线路过滤，不能把所有线路都罗列出来。
    std::vector<std::size_t> visible;
    std::vector<std::wstring> seen;
    const std::wstring cur_line = st->line_label;
    auto append_visible = [&](bool filter_line) {
        for (std::size_t i = 0; i < st->episodes.size(); ++i) {
            const auto& ep = st->episodes[i];
            if (ep.url.empty()) continue;
            if (filter_line && !cur_line.empty() && !ep.line.empty() &&
                ep.line != cur_line)
                continue;
            const std::wstring key = ep.url.empty() ? ep.title : ep.url;
            bool dup = false;
            for (const auto& k : seen) {
                if (k == key) { dup = true; break; }
            }
            if (dup) continue;
            seen.push_back(key);
            visible.push_back(i);
        }
    };
    append_visible(true);
    if (visible.empty()) {
        seen.clear();
        append_visible(false);
    }
    int current_row = -1;
    for (std::size_t r = 0; r < visible.size(); ++r) {
        const std::size_t i = visible[r];
        if (static_cast<int>(i) == current) current_row = static_cast<int>(r);
        std::wstring label = st->episodes[i].title.empty()
                                 ? L"第 " + std::to_wstring(r + 1) + L" 集"
                                 : st->episodes[i].title;
        if (label.size() > 80) label = label.substr(0, 79) + L"…";
        const LRESULT row =
            SendMessageW(list, LB_ADDSTRING, 0,
                         reinterpret_cast<LPARAM>(label.c_str()));
        if (row >= 0)
            SendMessageW(list, LB_SETITEMDATA, static_cast<WPARAM>(row),
                         static_cast<LPARAM>(i));
    }
    st->episode_panel_count = static_cast<int>(visible.size());
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    if (current_row >= 0) {
        SendMessageW(list, LB_SETCURSEL, static_cast<WPARAM>(current_row), 0);
        const int top = std::max(0, current_row - 4);
        SendMessageW(list, LB_SETTOPINDEX, static_cast<WPARAM>(top), 0);
    }
    TouchInput(st);
    // 填充/设置当前项期间 open=false，避免 LB_SETCURSEL 的通知被当成
    // 用户点击而立即切集。
    st->episode_panel_open = true;
    st->source_menu_open = true;   // 面板打开期间控制条不自动隐藏
    ShowWindow(st->episode_panel, SW_SHOW);
    UpdateEpisodePanelLayout(st);   // 先显示再量尺寸（内部会跳过隐藏窗口）
    SetWindowPos(st->episode_panel, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetFocus(list);
    AppendUiLog("EPISODE panel items=" + std::to_string(visible.size()) +
                " checked=" + std::to_string(current_row) + " line=" +
                core::WideToUtf8(cur_line) + " first=" +
                (st->episodes.empty() ? std::string()
                                      : core::WideToUtf8(st->episodes.front().title)));
    InvalidateRect(st->hwnd, nullptr, FALSE);
}

namespace {

// HLS 总时长探测：协议插件 / MF 直连路径都不会走「全量拼接」线程，而
// IMFMediaEngine 在 HLS 流上通常拿不到时长（GetDuration 返回 NaN）→ 时间
// 恒显示 --:--，进度条也没有可映射的总长度（用户反馈「总时长没显示、拖不动」）。
// 这里单独拉一次 m3u8，把 #EXTINF 之和回传主线程（WM_USER+11）。
void ProbeHlsDuration(HWND hwnd, const std::wstring& url,
                      const std::map<std::string, std::string>& headers,
                      unsigned serial) {
    if (!hwnd || url.empty()) return;
    std::thread([hwnd, url, headers, serial] {
        try {
            musicfree::NetworkConfig cfg;
            for (const auto& h : headers)
                if (_stricmp(h.first.c_str(), "user-agent") == 0)
                    cfg.user_agent = core::Utf8ToWide(h.second);
            const std::string base = core::WideToUtf8(url);
            // 带上站点配置的 UA / Referer：不少 m3u8 直链缺 Referer 会 403。
            std::string playlist = musicfree::DownloadText(base, cfg, headers);
            if (playlist.find("#EXTM3U") == std::string::npos) return;
            // 主列表：取第一个子 m3u8 再解析一层（与拼接链路同一规则）。
            if (playlist.find("#EXT-X-STREAM-INF") != std::string::npos) {
                std::string child;
                bool take_next = false;
                std::stringstream ss(playlist);
                std::string ln;
                while (std::getline(ss, ln)) {
                    while (!ln.empty() &&
                           (ln.back() == '\r' || ln.back() == '\n'))
                        ln.pop_back();
                    if (ln.empty()) continue;
                    if (take_next && ln[0] != '#') { child = ln; break; }
                    if (ln.rfind("#EXT-X-STREAM-INF", 0) == 0)
                        take_next = true;
                }
                if (child.empty()) return;
                playlist = musicfree::DownloadText(JoinSegmentUrl(base, child),
                                                   cfg, headers);
            }
            double total = 0.0;
            std::stringstream ss(playlist);
            std::string ln;
            while (std::getline(ss, ln)) {
                if (ln.rfind("#EXTINF:", 0) != 0) continue;
                const size_t comma = ln.find(',');
                const std::string num = ln.substr(
                    8, comma == std::string::npos ? std::string::npos
                                                  : comma - 8);
                try {
                    const double d = std::stod(num);
                    if (std::isfinite(d) && d > 0.0) total += d;
                } catch (...) {
                }
            }
            if (total > 0.0)
                PostMessageW(hwnd, WM_USER + 11,
                             static_cast<WPARAM>(total * 1000.0),
                             static_cast<LPARAM>(serial));
        } catch (...) {
            // 探测失败不影响播放：时长继续用后端返回值。
        }
    }).detach();
}

} // namespace

void OpenSourceAt(PlayerState* st, int index) {
    if (!st || index < 0 || index >= static_cast<int>(st->sources.size())) return;
    // 换线路（同一集）要保留进度：记住当前位置，首帧就绪后由 on_ready 的
    // pending_start_ms 续播逻辑自动 SeekTo（用户反馈「切换了源之后，进度也
    // 并没有还原」）。判定依据：index 真的变化（换线）且 start_applied
    // （当前集已正常播过）——换集走 ShowVideoPlayer 会先把 start_applied
    // 置 false 并重算 source_index，不会误触发。
    // ★ 进度基准存 resume_pos：连续换源链（时长校验再换）中中间源还没播出
    //   进度、play_clock_base 已被清 0，只看即时位置会丢基准 → 从头开始。
    // ★★ 2026-11-27 回归修复：换源续播不能只看 start_applied。连续换源链里
    //   中间源若还没出画面就卡住/失败（buffer-timeout），start_applied 会是
    //   false，旧条件直接跳过 → resume_pos 基准丢失 → 后续换源从头播。
    //   现在：先在当前源正常播过（start_applied）时用即时位置刷新基准；
    //   随后只要 resume_pos 有效就写入 pending（不再依赖 start_applied）。
    if (index != st->source_index) {
        const double pos = CurrentPosition(st);
        // ★ 2026-12-10 从头播放根因：旧实现只在 start_applied（历史续播）
        //   时刷新基准，而从 0 正常播到中途的用户 start_applied 永远是
        //   false → resume_pos=0 → 自动换源从片头开始（真机 15:25 现场）。
        //   只要当前源出过画面且位置 >3s，即时位置就是续播基准；错误后
        //   时钟被重锚定时还有 AdvancePlayClock 持续维护的 resume_pos 兜底。
        if (st->got_ready && pos > 3.0) st->resume_pos = pos;
        if (st->resume_pos > 3.0) {                // 连续换源：沿用已存基准
            st->pending_start_ms =
                static_cast<int>(st->resume_pos * 1000.0);
            st->start_applied = false;
            AppendUiLog("SOURCE resume " +
                        std::to_string(static_cast<int>(st->resume_pos)) +
                        "s from line " + std::to_string(st->source_index) +
                        " -> " + std::to_string(index));
        }
    }
    st->source_index = index;
    // 换线路 / 重新打开源：先拆掉上一条线路的网页宿主，否则旧网页会盖在新源上。
    if (st->hls_web) { st->hls_web->Stop(); st->hls_web.reset(); }
    st->hls_web_mode = false;
    st->web_host.reset();
    st->web_resolve_hidden = false;
    const bool was_web = st->web_mode;
    st->web_mode = false;
    if (was_web) AppendUiLog("MODE web=0 (switch to native)");
    // 从网页内嵌播放切回原生播放：重新排一次，恢复原生控制栏。
    if (was_web) LayoutPlayer(st);
    // 换源 = 重新开始播放：清掉「用户暂停」标记，否则新源出画面后所有卡住
    // 判定/恢复都被跳过，真卡住也不会自救。
    st->user_paused = false;
    // 同一播放窗换集 / 换线：上一轮 HLS 拼接、下载、解析若还在跑，必须取消并
    // 复位标志，否则新地址会被「已有拼接在跑」直接跳过，旧的完成消息还会把
    // 上一集画面顶上来。
    if (st->hls_shared) {
        st->hls_shared->cancel = true;
        st->hls_shared.reset();
    }
    st->hls_running = false;
    st->hls_direct = false;
    st->hls_percent = 0;
    st->download_running = false;
    st->resolving = false;
    // catvod 播放串常把请求头内联在尾部（.m3u8${"Referer":"..."} /
    // @Referer=...）。必须在「判定是否直链 / 交给 MF」之前剥掉，并进
    // open_headers —— 否则 HLS 切片请求没有 Referer 一律 403。
    {
        std::map<std::string, std::string> inline_headers;
        const std::string clean = ttplayer::video::ParseInlinePlayHeaders(
            core::WideToUtf8(st->sources[index].url), inline_headers);
        if (!clean.empty() &&
            clean != core::WideToUtf8(st->sources[index].url)) {
            st->sources[index].url = core::Utf8ToWide(clean);
            for (const auto& kv : inline_headers)
                if (!kv.first.empty() && !kv.second.empty())
                    st->open_headers[kv.first] = kv.second;
        }
    }
    const VideoPlayerSource& src = st->sources[index];
    // 换线路重置一次「已试过播放器」；同一线路因解析结果重开时保持 true，
    // 避免 ResolveVideoUrl 反复跑 player 造成无限循环。
    if (st->player_tried_index != index) {
        st->player_tried_index = index;
        st->player_tried = false;
    }
    st->line_label = src.name.empty()
        ? (L"线路 " + std::to_wstring(index + 1)) : src.name;
    st->error_text.clear();
    st->got_ready = false;
    st->opened_ok = false;
    st->hls_prepared.clear();
    // 换线路：清掉上一条线路的时长兜底与拖动状态，避免旧时长挂在新视频上。
    ++st->open_serial;   // 让上一轮后台时长探测的迟到结果失效
    st->duration_hint = 0.0;
    st->drag_pos = 0.0;
    st->drag_ratio = 0.0;
    st->dragging_progress = false;
    // 换集/换线路必须清「上一轮代理不支持 Range」标志，否则本来可拖的新线路
    // 会被旧标志一直挡住（旧代码只在 StartProtocolPlayback 里清）。
    st->seek_unsupported = false;
    st->web_state = VideoWebState{};
    // 换集/换线路：清掉上一轮的代理 URL 与时间基准，避免对本地 ts /
    // 直链也误用「按起点重启会话」。StartProtocolPlayback 会重新设置。
    st->protocol_media_url.clear();
    ResetPlayClock(st, 0.0);
    st->error_retried = false;
    st->error_retry_count = 0;      // 新线路：重新给几次同源重试机会
    st->source_reload_count = 0;    // 新线路：重载预算重新计算
    st->last_recover_tick = 0;
    st->video_w = 0;          // 换集/换线路：重新探测显示比例，别套用上一部片
    st->video_h = 0;
    // HLS：独立探测一次总时长（协议插件 / 直连都不会走拼接线程的时长回传）。
    if (LooksLikeHlsUrl(src.url))
        ProbeHlsDuration(st->hwnd, src.url, st->open_headers, st->open_serial);
    AppendUiLog("SWITCH close protocol begin from line " +
                std::to_string(st->source_index));
    CloseProtocolSession(st);   // 换线路：异步收掉上一条线路的协议会话
    AppendUiLog("SWITCH close protocol dispatched");
    // 切换源全程保持渲染子窗口隐藏：旧 MF 引擎在「可见」状态下被 Close() 拆掉，
    // video_host（STATIC 默认背景）会闪一下灰底，整片视频区都跟着闪，看起来就是
    // 「整个窗口闪烁」。正确做法是拆旧引擎、开新引擎时都保持隐藏，等 on_ready
    // （首帧就绪，WM_USER+1）再把子窗口放出来——那时 MF 已有画面，无灰闪。
    if (st->video_host) ShowWindow(st->video_host, SW_HIDE);
    AppendUiLog("SWITCH backend close begin");
    if (st->backend) st->backend->Close();
    AppendUiLog("SWITCH backend close done");

    // ---- 数据接口快速通道：返回 JSON 的选集地址 ----
    // 6huo 这类「预告片」源的选集地址是 ?view=api&mode=download-data，
    // 请求它直接返回 {"movurl":"http://…/xxx.mov"}。若交给下面的网页协议
    // 插件，它会当播放页爬十几秒；再兜底到 WebView2 就变成「一屏 JSON 文本」。
    // 这里先直接把 JSON 里的直链取出来重开，通常 1 秒内出画面。
    if (ttplayer::video::LooksLikeJsonApiUrl(core::WideToUtf8(src.url))) {
        st->resolving = true;
        if (st->video_host) ShowWindow(st->video_host, SW_HIDE);
        const std::string api_url = core::WideToUtf8(src.url);
        const auto headers = st->open_headers;
        const HWND hwnd = st->hwnd;
        AppendUiLog("JSONAPI src=" +
                    RedactUrl(api_url).substr(0, 120));
        std::thread([api_url, headers, hwnd]() {
            std::string media;
            try {
                musicfree::NetworkConfig cfg;
                for (const auto& h : headers)
                    if (_stricmp(h.first.c_str(), "user-agent") == 0)
                        cfg.user_agent = core::Utf8ToWide(h.second);
                media = ttplayer::video::ResolveJsonApiMedia(api_url, cfg, headers);
            } catch (...) {
            }
            if (media.empty()) {
                PostMessageW(hwnd, WM_USER + 9, 0,
                             reinterpret_cast<LPARAM>(_strdup(
                                 "该线路是数据接口（返回 JSON），里面没有可播放的"
                                 "媒体直链。请点标题栏「切换源」换一条线路。")));
                return;
            }
            PostMessageW(hwnd, WM_USER + 7, 0,
                         reinterpret_cast<LPARAM>(
                             new ResolvedMedia{core::Utf8ToWide(media), {}}));
        }).detach();
        InvalidateRect(st->hwnd, nullptr, FALSE);
        return;
    }

    // ---- HLS 优先走 WebView2 + hls.js 引擎（TVBox 同架构：MSE 直接解码远端 m3u8，
    //      根治本地 chunked 拼接流假 EOF、重开 seek、时钟漂移、缓存逐出循环）。
    //      环境变量 TTPLAYER_HLS_WEB=0 可强制切回原生 HLS 插件；引擎不可用时自动回退。----
    if (LooksLikeHlsUrl(src.url) &&
        src.url.find(L"127.0.0.1") == std::wstring::npos &&
        src.url.find(L"localhost") == std::wstring::npos) {
        bool hls_web_allowed = true;
        wchar_t envbuf[16]{};
        const DWORD elen = GetEnvironmentVariableW(L"TTPLAYER_HLS_WEB", envbuf, 16);
        if (elen > 0 && elen < 16 && wcscmp(envbuf, L"0") == 0) hls_web_allowed = false;
        if (hls_web_allowed) {
            double start_sec = 0.0;
            if (!st->start_applied && st->pending_start_ms > 0) {
                start_sec = st->pending_start_ms / 1000.0;
                st->start_applied = true;
                st->pending_start_ms = 0;
            }
            const VideoWebHostFactory factory = GetVideoWebHostFactory();
            wchar_t exep[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exep, MAX_PATH);
            const std::filesystem::path hlsjs_path =
                std::filesystem::path(exep).parent_path() / L"video" / L"protocols" / L"hls.min.js";
            auto server = std::make_shared<HlsWebServer>();
            if (factory && server->Start(src.url, st->open_headers, start_sec, hlsjs_path)) {
                st->web_host = factory(st->hwnd, st->content, server->Url());
                if (st->web_host) {
                    st->hls_web = server;
                    st->hls_web_mode = true;
                    st->web_mode = true;
                    st->web_state = VideoWebState{};
                    st->got_ready = true;
                    st->playing = true;
                    st->user_paused = false;
                    st->buffering = true;
                    st->buffering_tick = GetTickCount();
                    st->buffer_percent = -1;
                    st->resolving = false;
                    st->hls_running = false;
                    st->web_resolve_hidden = false;
                    const HWND host = st->hwnd;
                    st->web_host->SetFullscreenCallback([host](bool on) {
                        PostMessageW(host, WM_USER + 12, on ? 1 : 0, 0);
                    });
                    st->web_host->SetStateCallback([host](const VideoWebState& s2) {
                        if (!::IsWindow(host)) return;
                        auto* copy = new VideoWebState(s2);
                        if (!::PostMessageW(host, WM_USER + 14, 0, reinterpret_cast<LPARAM>(copy)))
                            delete copy;
                    });
                    st->web_host->SetEventCallback([host](const std::string& ev) {
                        if (!::IsWindow(host)) return;
                        char* copy = _strdup(ev.c_str());
                        if (!copy) return;
                        if (!::PostMessageW(host, WM_USER + 60, 0, reinterpret_cast<LPARAM>(copy)))
                            free(copy);
                    });
                    LayoutPlayer(st);
                    st->web_host->Resize(st->content);
                    AppendUiLog("MODE hls_web=1 (WebView2 + hls.js) start=" +
                                std::to_string(static_cast<int>(start_sec)) +
                                " url=" + RedactUrl(core::WideToUtf8(src.url)).substr(0, 160));
                    InvalidateRect(st->hwnd, nullptr, FALSE);
                    return;
                }
            }
            server->Stop();
            AppendUiLog("HLSWEB fallback to native (WebView2 or hls.min.js unavailable)");
        }
    }

    // ---- 通用协议路由：所有 URL 先问 AddIn\ttp_v_*.dll ----
    // HLS(m3u8) / WEB(网页页) / DASH(.mpd) / M3U(直播列表) 各按 probe
    // 置信度认领；无人认领或打不开时才落到下面的解析 / 直连 / 拼接兜底。
    // ⚠ 以前只有 m3u8 和网页两类会问插件，新增协议插件必须走这条统一入口。
    {
        std::wstring media_url, ua, ref;
        for (const auto& h : st->open_headers) {
            if (_stricmp(h.first.c_str(), "user-agent") == 0)
                ua = core::Utf8ToWide(h.second);
            else if (_stricmp(h.first.c_str(), "referer") == 0)
                ref = core::Utf8ToWide(h.second);
        }
        const std::wstring options = BuildProtocolOptions(st);
        AppendUiLog("SWITCH protocol open begin");
        ProtocolSession* session = VideoProtocolRegistry::Instance().Open(
            src.url, ua, ref, 8000, options, &media_url);
        AppendUiLog("SWITCH protocol open done session=" +
                    std::to_string(reinterpret_cast<uintptr_t>(session)));
        if (session) {
            // WEB 协议常把分享页解析成「远程 m3u8」。直接把这个 m3u8 交给 MF：
            // 多数机器没有 HLS 媒体源 → 播放失败 → 回退内嵌网页（站点自带控制条
            // 与我们的控制条叠成两层，而且外层进度条控制不了内嵌播放器）。
            // 这里改成再用 HLS 协议打开这个 m3u8，拿本地 Range 代理流播放：
            // 单层原生控制条、可拖动进度、可探测总时长。
            std::wstring play_media = media_url;
            ProtocolSession* play_session = session;
            ProtocolSession* hls_session = nullptr;
            std::wstring hls_media;
            const bool remote_hls =
                LooksLikeHlsUrl(media_url) &&
                media_url.find(L"127.0.0.1") == std::wstring::npos &&
                media_url.find(L"localhost") == std::wstring::npos;
            if (remote_hls) {
                hls_session = VideoProtocolRegistry::Instance().Open(
                    media_url, ua, ref, 8000, options, &hls_media);
                if (hls_session && !hls_media.empty()) {
                    play_session = hls_session;
                    play_media = hls_media;
                } else if (hls_session) {
                    CloseProtocolSessionDetached(hls_session,
                                                 "hls-open-no-media");
                }
            }
            AppendUiLog(
                "PROTO src=" +
                RedactUrl(core::WideToUtf8(src.url)).substr(0, 120) +
                " web_media=" +
                RedactUrl(core::WideToUtf8(media_url)).substr(0, 120) +
                " remote_hls=" + (remote_hls ? "1" : "0") +
                " hls_session=" + (hls_session ? "1" : "0"));
            if (StartProtocolPlayback(st, play_session, play_media)) {
                if (play_session != session)
                    CloseProtocolSessionDetached(session,
                                                 "web-replaced-by-hls");
                if (remote_hls)
                    ProbeHlsDuration(st->hwnd, media_url, st->open_headers,
                                     st->open_serial);
                return;
            }
            CloseProtocolSessionDetached(hls_session, "playback-open-fail-hls");
            CloseProtocolSessionDetached(session, "playback-open-fail-web");
        }
    }

    // ---- 网页地址兜底：主程序内解析链（parses + 播放页正则）----
    // 只有网页协议插件不存在/不认领时才到这里；失败原因走 WM_USER+9 原样显示。
    const std::string line_flag = core::WideToUtf8(src.name);  // vod_play_from
    // 自定义 flag 的播放串（加密串常伪装成 .m3u8）即使看起来是直链，也要先过
    // 一次播放器 / flag 解析器。只试一次，避免解析结果回传后无限重入。
    const bool need_player = !st->player_tried && !line_flag.empty() &&
                             !ttplayer::video::IsBuiltinPlayerFlag(line_flag);
    if (need_player) st->player_tried = true;
    if (need_player ||
        (!LooksPlayableMediaUrl(src.url) && !LooksLikeHlsUrl(src.url))) {
        st->resolving = true;
        if (st->video_host) ShowWindow(st->video_host, SW_HIDE);
        const auto url = src.url;
        const auto parses = st->parses;
        const auto headers = st->open_headers;
        // 重开（player_tried 已置位）时不再把 flag 传进去，防止重复跑 JS 播放器。
        const std::string flag = need_player ? line_flag : std::string();
        const std::string player_url = need_player ? st->player_url : std::string();
        const std::string player_base_url = st->player_base_url;
        const HWND hwnd = st->hwnd;
        std::thread([url, parses, headers, flag, player_url, player_base_url, hwnd]() {
            try {
                musicfree::NetworkConfig cfg;
                for (const auto& h : headers)
                    if (_stricmp(h.first.c_str(), "user-agent") == 0)
                        cfg.user_agent = core::Utf8ToWide(h.second);
                const auto r = ResolveVideoUrl(core::WideToUtf8(url), parses, cfg,
                                               headers, flag, player_url,
                                               player_base_url);
                if (r.url.empty()) {
                    PostMessageW(hwnd, WM_USER + 9, 0,
                                 reinterpret_cast<LPARAM>(_strdup(
                                     "网页协议插件与本地解析链都没能拿到媒体直链。\n\n"
                                     "优酷/腾讯等官方网页线路需要站外解析接口："
                                     "请在「视频源」里导入带 parses 段的影视仓配置；"
                                     "分享页线路则必须由站点自己的解析接口处理。\n\n"
                                     "也可以点标题栏「切换源」换一条 m3u8/mp4 线路。")));
                    return;
                }
                PostMessageW(hwnd, WM_USER + 7, 0,
                             reinterpret_cast<LPARAM>(
                                 new ResolvedMedia{core::Utf8ToWide(r.url), r.headers}));
            } catch (const std::exception& e) {
                PostMessageW(hwnd, WM_USER + 9, 0,
                             reinterpret_cast<LPARAM>(_strdup(e.what())));
            }
        }).detach();
        InvalidateRect(st->hwnd, nullptr, FALSE);
        return;
    }

    if (LooksLikeHlsUrl(src.url)) {
        // 协议插件（ttp_v_hls.dll）已在上面的通用协议路由里尝试过；
        // 走到这里说明 DLL 不存在或 MF 打不开本地代理 → 用原链路兜底。
        // ---- 无协议插件 → MF 直连试 8 秒 → 全量拼接（原有链路）----
        if (st->backend && !st->hls_running) {
            st->hls_direct = true;
            st->hls_direct_deadline = GetTickCount() + 8000;
            st->opened_ok = st->backend->Open(st->video_host, src.url,
                                               st->open_headers);
            if (st->opened_ok) {
                st->backend->Play();
                st->hls_running = true;      // 复用「正在缓冲」浮层
                st->hls_percent = 0;
                st->hls_shared = std::make_shared<HlsShared>();
                std::weak_ptr<HlsShared> weak = st->hls_shared;
                const HWND hwnd = st->hwnd;
                // 兜底线程：8 秒内既没出画面也没报错 → 主动回退到拼接路径。
                std::thread([weak, hwnd]() {
                    try {
                        const auto deadline = GetTickCount() + 8500;
                        while (GetTickCount() < deadline) {
                            if (!weak.lock()) return;
                            Sleep(200);
                        }
                        if (auto s = weak.lock())
                            PostMessageW(hwnd, WM_USER + 8, 0, 0);
                    } catch (const std::exception& e) {
                        AppendUiLog(std::string("EXC hls wait: ") + e.what());
                    } catch (...) {
                        AppendUiLog("EXC hls wait: unknown");
                    }
                }).detach();
                InvalidateRect(st->hwnd, nullptr, FALSE);
                return;
            }
            st->hls_direct = false;   // 系统不支持 HLS 源 → 走拼接
        }
        // ---- ② 回退：后台拼接全部 ts 分段成本地 .ts ----
        // 拼接期间窗口显示「正在缓冲 n%」。
        if (st->hls_running) return;   // 已有一轮拼接在跑
        StartHlsConcat(st, src);
        return;
    }
    if (st->backend) {
        st->opened_ok = st->backend->Open(st->video_host, src.url,
                                          st->open_headers);
        if (st->opened_ok) {
            st->backend->Play();
        } else if (!st->open_headers.empty() &&
                   LooksPlayableMediaUrl(src.url)) {
            // MF 窗口化后端无法携带请求头，带 Referer/鉴权的直链直接交给 MF
            // 会失败（表现为「无法播放」）。退回：用带请求头的下载链路把整段落盘
            // 成临时文件，再交给 MF（与 HLS 拼接同源）。后台线程跑，避免阻塞 UI。
            st->download_running = true;
            const auto headers = st->open_headers;
            const auto url = src.url;
            const HWND hwnd = st->hwnd;
            std::thread([headers, url, hwnd]() {
                try {
                    musicfree::NetworkConfig cfg;
                    for (const auto& h : headers)
                        if (_stricmp(h.first.c_str(), "user-agent") == 0)
                            cfg.user_agent = core::Utf8ToWide(h.second);
                    auto data = musicfree::DownloadBinary(core::WideToUtf8(url),
                                                         cfg, headers);
                    if (!data.empty()) {
                        wchar_t tmp[MAX_PATH]{};
                        GetTempPathW(MAX_PATH, tmp);
                        auto dir = std::filesystem::path(tmp) / L"TTPlayerVid";
                        std::error_code ec;
                        std::filesystem::create_directories(dir, ec);
                        // 扩展名沿用 URL，便于 MF 选对解封装器。
                        std::wstring ext = L".mp4";
                        const std::string u8 = core::WideToUtf8(url);
                        const size_t dot = u8.rfind('.');
                        if (dot != std::string::npos) {
                            const std::string e = u8.substr(dot);
                            if (e.size() <= 6) ext = core::Utf8ToWide(e);
                        }
                        std::uint64_t h = 1469598103934665603ULL;
                        for (unsigned char ch : u8) {
                            h ^= ch; h *= 1099511628211ULL;
                        }
                        wchar_t fn[40];
                        swprintf_s(fn, L"%016llx%ls",
                                   static_cast<unsigned long long>(h), ext.c_str());
                        const auto p = dir / fn;
                        std::ofstream f(p, std::ios::binary | std::ios::trunc);
                        f.write(reinterpret_cast<const char*>(data.data()),
                                static_cast<std::streamsize>(data.size()));
                        f.close();
                        if (f)
                            PostMessageW(hwnd, WM_USER + 6, 100,
                                         reinterpret_cast<LPARAM>(
                                             new std::wstring(p.wstring())));
                        else
                            PostMessageW(hwnd, WM_USER + 4, 0,
                                         reinterpret_cast<LPARAM>(_strdup(
                                             "下载落盘失败")));
                    } else {
                        PostMessageW(hwnd, WM_USER + 4, 0,
                                     reinterpret_cast<LPARAM>(_strdup(
                                         "下载失败（空响应）")));
                    }
                } catch (const std::exception& e) {
                    PostMessageW(hwnd, WM_USER + 4, 0,
                                 reinterpret_cast<LPARAM>(_strdup(e.what())));
                }
            }).detach();
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        } else {
            st->error_text = LooksPlayableMediaUrl(src.url)
                ? L"无法打开该视频地址"
                : L"该线路是网页分享链接，需要「视频源」配置里带 parses 解析"
                  L"接口，网页协议插件才能拿到真实播放地址。\n\n"
                  L"请点标题栏「切换源」换一条线路，或换一部影片。";
            // 渲染子窗口盖在父窗之上，不藏起来的话「播放失败」浮层看不见，
            // 用户只看到一片空白（用户反馈「播放窗口一直无法正常播放」）。
            AppendPlayFailLog(
                "类型: MF 直接打开失败\n影片/集名: " +
                core::WideToUtf8(st->title_text) + "\n当前线路: " +
                core::WideToUtf8(st->line_label) + "\n当前地址: " +
                core::WideToUtf8(src.url) + "\n失败原因: " +
                core::WideToUtf8(st->error_text) + "\n");
            if (st->video_host) ShowWindow(st->video_host, SW_HIDE);
        }
    }
    InvalidateRect(st->hwnd, nullptr, FALSE);
}

void ShowVideoPlayer(HWND owner, const std::wstring& url, const std::wstring& title,
                     const std::wstring& line_label,
                     const skin::BrowserSkin* browser_skin,
                     const std::map<std::string, std::string>& headers,
                     const std::vector<VideoPlayerSource>& sources,
                     const std::vector<VideoParse>& parses,
                     const std::string& player_url,
                     const std::string& player_base_url,
                     const std::vector<VideoPlayerEpisode>& episodes,
                     int start_ms, const std::wstring& history_id) {
    // 当前集下标：历史记录用它续播「第 N 集」，切集后也据此更新。
    auto find_episode = [](const std::vector<VideoPlayerEpisode>& eps,
                           const std::wstring& target) -> int {
        for (size_t i = 0; i < eps.size(); ++i)
            if (!eps[i].url.empty() && eps[i].url == target)
                return static_cast<int>(i);
        return eps.empty() ? -1 : 0;
    };
    // ── 复用已打开的播放窗 ──────────────────────────────────────────
    // 点另一集 / 另一部片时不再叠一个新窗口：直接让现有播放窗切到新地址、
    // 更新标题与线路表，并置于前台（用户要求「在原有窗口播放」）。
    if (g_player && IsWindow(g_player->hwnd)) {
        PlayerState* st = g_player;
        st->owner = owner;
        st->base_title = title;
        // 选集列表：切集/切片都要刷新（电影传空 → 隐藏「选集」按钮）。
        st->episodes = episodes;
        st->current_ep = find_episode(episodes, url);
        st->history_id = history_id;
        st->pending_start_ms = start_ms;
        st->start_applied = false;
        // 换片/换集：清掉上一条线路的恢复状态（时长校验、缓冲、恢复预算），
        // 避免对新内容误用旧基准。
        st->switch_expect_dur = 0.0;
        st->switch_manual = false;
        st->buffering = false;
        st->recover_budget = 0;
        st->stall_rounds = 0;
        // 新片重新测速（候选源都换了）。
        st->source_speeds.clear();
        st->speed_probe_started = false;
        // 新片：进度基准与换线提示一并清掉。
        st->resume_pos = 0.0;
        st->error_retry_count = 0;
        st->source_reload_count = 0;
        st->last_recover_tick = 0;
        st->switching_hint = false;
        st->last_history_save = GetTickCount();
        st->title_text = L"千千静听 · " +
                         (title.empty() ? std::wstring(L"视频播放") : title);
        st->open_headers = headers;
        st->parses = parses;
        st->player_url = player_url;
        st->player_base_url = player_base_url;
        if (st->parses.empty()) st->parses = LoadBuiltinParses();
        if (browser_skin) {
            st->browser_skin = browser_skin;
            st->skinned = true;
            st->skin_transparent =
                frame::TransparentColor(nullptr, *browser_skin);
        }
        std::wstring clean_url = url;
        {
            const size_t scheme = clean_url.find(L"://");
            const size_t hash = clean_url.find(L'#');
            if (scheme != std::wstring::npos && hash != std::wstring::npos &&
                hash > scheme + 2)
                clean_url = clean_url.substr(0, hash);
        }
        if (sources.empty()) {
            st->sources = {{clean_url, line_label}};
            st->source_index = 0;
        } else {
            st->sources = sources;
            st->source_index = -1;
            for (size_t i = 0; i < st->sources.size(); ++i)
                if (st->sources[i].url == clean_url) {
                    st->source_index = static_cast<int>(i);
                    break;
                }
            if (st->source_index < 0) {
                st->sources.push_back({clean_url, line_label});
                st->source_index =
                    static_cast<int>(st->sources.size()) - 1;
            } else {
                st->sources[st->source_index].url = clean_url;
            }
        }
        st->line_label = line_label;
        st->auto_source_tried = 0;   // 新一集/新片：重新允许自动换线兜底
        st->same_src_retry_index = -1;
        st->resolve_retry_pending = false;
        KillTimer(st->hwnd, 2);
        st->error_text.clear();
        st->web_host.reset();
        st->web_mode = false;
        SetWindowTextW(st->hwnd, st->title_text.c_str());
        LayoutPlayer(st);
        OpenSourceAt(st, st->source_index);
        if (IsIconic(st->hwnd)) ShowWindow(st->hwnd, SW_RESTORE);
        SetForegroundWindow(st->hwnd);
        return;
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = VideoPlayerProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TTPlayerVideoPlayerWnd";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    // 复用主窗口的应用图标：自绘 WS_POPUP 窗口不会自动显示系统标题栏图标，
    // 左上角会显得「不像一个应用窗口」。任务栏 / Alt-Tab 也一并用它。
    HICON app_icon = nullptr;
    {
        const HWND main = FindWindowW(L"TTPlayer_PlayerWnd", nullptr);
        if (main) {
            app_icon = reinterpret_cast<HICON>(
                SendMessageW(main, WM_GETICON, ICON_SMALL, 0));
            if (!app_icon)
                app_icon = reinterpret_cast<HICON>(
                    SendMessageW(main, WM_GETICON, ICON_BIG, 0));
        }
        if (!app_icon) app_icon = LoadIconW(nullptr, IDI_APPLICATION);
    }
    wc.hIcon = app_icon;
    RegisterClassW(&wc);

    auto* st = new PlayerState();
    st->owner = owner;
    st->app_icon = app_icon;
    st->base_title = title;
    st->episodes = episodes;   // 剧集选集列表（电影为空）
    st->current_ep = find_episode(episodes, url);
    st->history_id = history_id;
    st->pending_start_ms = start_ms;
    st->last_history_save = GetTickCount();
    // 标题栏带应用名前缀，左上角（图标 + 应用名 + 片名）形成完整窗口标识。
    st->title_text = L"千千静听 · " +
                     (title.empty() ? std::wstring(L"视频播放") : title);
    st->line_label = line_label;
    st->last_input = GetTickCount();
    st->browser_skin = browser_skin;
    st->skinned = browser_skin != nullptr;
    st->open_headers = headers;
    st->parses = parses;   // 影视仓 parses：播放页地址 → 媒体直链
    st->player_url = player_url;
    st->player_base_url = player_base_url;
    // 配置未提供 parses（影视仓配置普遍不带）→ 启用内置默认解析接口，
    // 否则优酷/腾讯/哔哩哔哩等官方网页线路无法「播放页 → 媒体直链」而失败。
    if (st->parses.empty())
        st->parses = LoadBuiltinParses();
    // 部分源把集名拼在地址后面（"...m3u8#第1期上"）——交给播放器前去掉 # 片段。
    std::wstring clean_url = url;
    {
        const size_t scheme = clean_url.find(L"://");
        const size_t hash = clean_url.find(L'#');
        if (scheme != std::wstring::npos && hash != std::wstring::npos &&
            hash > scheme + 2)
            clean_url = clean_url.substr(0, hash);
    }
    if (sources.empty()) {
        st->sources = {{clean_url, line_label}};
        st->source_index = 0;
    } else {
        st->sources = sources;
        st->source_index = -1;
        for (size_t i = 0; i < st->sources.size(); ++i)
            if (st->sources[i].url == clean_url) {
                st->source_index = static_cast<int>(i);
                break;
            }
        if (st->source_index < 0) {
            // ⚠ 不能用「覆盖第 0 项」兜底：那会把别的线路的名字安到当前
            // 地址上（真机出现过「线路 ffm3u8 却播 /share/ 网页」）。
            // 找不到就追加一条属于当前线路的记录。
            st->sources.push_back({clean_url, line_label});
            st->source_index = static_cast<int>(st->sources.size()) - 1;
        } else {
            st->sources[st->source_index].url = clean_url;  // 存清理版
        }
    }
    if (st->skinned)
        st->skin_transparent = frame::TransparentColor(nullptr, *browser_skin);
    st->auto_source_tried = 0;   // 新一集/新片：重新允许自动换线兜底
    st->same_src_retry_index = -1;
    st->resolve_retry_pending = false;
    // WS_CLIPCHILDREN：video_host（MF 渲染面子窗口）区域不被父窗重绘覆盖，
    // 否则播放中任何一次窗口重绘都会先把画面刷黑再恢复（肉眼可见的闪烁）。
    const DWORD style = (st->skinned ? (WS_POPUP | WS_VISIBLE)
                                     : (WS_POPUP | WS_VISIBLE | WS_THICKFRAME)) |
                        WS_CLIPCHILDREN;
    // 恢复上次的位置/大小（首次运行仍用系统默认位置）。保存的坐标可能因换
    // 显示器/分辨率整体落在屏幕外，这时夹回主屏工作区，避免「打开了却看不见」。
    int win_x = CW_USEDEFAULT, win_y = CW_USEDEFAULT, win_w = 880, win_h = 540;
    bool restore_maximized = false;
    RECT saved{};
    if (LoadVideoWindowPlacement(&saved, &restore_maximized)) {
        const int w = saved.right - saved.left;
        const int h = saved.bottom - saved.top;
        if (!MonitorFromRect(&saved, MONITOR_DEFAULTTONULL)) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(
                    MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY),
                    &mi)) {
                const int work_w = mi.rcWork.right - mi.rcWork.left;
                const int work_h = mi.rcWork.bottom - mi.rcWork.top;
                win_w = std::min(w, work_w - 48);
                win_h = std::min(h, work_h - 48);
                win_x = mi.rcWork.left + 24;
                win_y = mi.rcWork.top + 24;
            }
        } else {
            // 恢复矩形必须「能拖能改」：尺寸超过工作区 92% 时按默认尺寸重新
            // 居中——即使历史文件里存了一个略小于整屏、但边缘已经贴到屏幕外
            // 的矩形（用户「打开就是窗口化全屏、无法修改尺寸」），也不会再
            // 出现「边框在屏幕外抓不到」的情况。
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            const bool have_mon =
                GetMonitorInfoW(MonitorFromRect(&saved,
                                                MONITOR_DEFAULTTONEAREST),
                                &mi) != FALSE;
            const int work_w = have_mon ? mi.rcWork.right - mi.rcWork.left : 0;
            const int work_h = have_mon ? mi.rcWork.bottom - mi.rcWork.top : 0;
            const bool too_big =
                work_w > 0 && work_h > 0 &&
                (w > work_w * 92 / 100 || h > work_h * 92 / 100);
            if (too_big) {
                win_w = std::min(880, work_w - 48);
                win_h = std::min(540, work_h - 48);
                win_x = mi.rcWork.left + (work_w - win_w) / 2;
                win_y = mi.rcWork.top + (work_h - win_h) / 2;
            } else {
                win_x = saved.left;
                win_y = saved.top;
                win_w = w;
                win_h = h;
            }
        }
    }
    // ⚠ 父/属主窗口传 nullptr：主窗口最小化时不能把播放窗一起最小化
    // （用户要求「最小化主窗口，播放窗继续显示」）。WS_EX_APPWINDOW 仍让
    // 它出现在任务栏；owner 参数只保留给「选集」菜单之类的弹窗归属。
    st->hwnd = CreateWindowExW(WS_EX_APPWINDOW, L"TTPlayerVideoPlayerWnd", L"",
        style, win_x, win_y, win_w, win_h, nullptr, nullptr,
        GetModuleHandleW(nullptr), st);
    if (!st->hwnd) { delete st; return; }
    // 全屏还原目标初始化为「创建时的正常窗口态」：即使窗口启动就处于被污染的
    // 假全屏（ToggleFullscreen 会跳过覆盖），退出全屏也能还原成可拖边框的窗口，
    // 而不是 0 矩形 / 空样式。
    GetWindowRect(st->hwnd, &st->saved_rect);
    st->saved_style = GetWindowLongPtrW(st->hwnd, GWL_STYLE);
    // 诊断：入口 / 皮肤 / 选集数量（排查「两个入口样式不一致」时先看这行）。
    AppendUiLog(std::string("PLAYER open skinned=") +
                (st->skinned ? "1" : "0") + " episodes=" +
                std::to_string(st->episodes.size()) + " history=" +
                (st->history_id.empty() ? "0" : "1") + " resume=" +
                std::to_string(st->pending_start_ms));
    if (restore_maximized) ShowWindow(st->hwnd, SW_MAXIMIZE);
    {
        // 诊断：启动时的窗口矩形 / 样式（用户反馈「打开就是窗口化全屏、
        // 改不了尺寸」时，一行即可确认是恢复出的矩形异常还是样式缺边框）。
        RECT wr{};
        GetWindowRect(st->hwnd, &wr);
        char t[220];
        std::snprintf(t, sizeof(t),
                      "WINDOW open rect=(%ld,%ld,%ld,%ld) style=0x%08llX "
                      "maximized=%d",
                      wr.left, wr.top, wr.right, wr.bottom,
                      static_cast<unsigned long long>(
                          GetWindowLongPtrW(st->hwnd, GWL_STYLE)),
                      restore_maximized ? 1 : 0);
        AppendUiLog(t);
    }
    if (app_icon) {
        SendMessageW(st->hwnd, WM_SETICON, ICON_SMALL,
                     reinterpret_cast<LPARAM>(app_icon));
        SendMessageW(st->hwnd, WM_SETICON, ICON_BIG,
                     reinterpret_cast<LPARAM>(app_icon));
    }
    SetWindowTextW(st->hwnd, st->title_text.c_str());  // 任务栏 / Alt-Tab 显示片名
    LayoutPlayer(st);
    if (st->skinned) {
        RECT c{};
        GetClientRect(st->hwnd, &c);
        frame::ApplyWindowRegion(st->hwnd, *st->browser_skin, st->skin_layout, c,
                                 st->skin_transparent,
                                 ui::ResolveScaleForWindow(st->hwnd));
    }

    VideoBackendCallbacks cb;
    cb.on_ready = [hwnd = st->hwnd] { PostMessageW(hwnd, WM_USER + 1, 0, 0); };
    cb.on_playing = [hwnd = st->hwnd](bool playing) {
        PostMessageW(hwnd, WM_USER + 2, playing ? 1 : 0, 0);
    };
    cb.on_end = [hwnd = st->hwnd] { PostMessageW(hwnd, WM_USER + 3, 0, 0); };
    cb.on_buffering = [hwnd = st->hwnd](bool buffering) {
        PostMessageW(hwnd, buffering ? WM_USER + 16 : WM_USER + 17, 0, 0);
    };
    cb.on_error = [hwnd = st->hwnd](const std::string& e) {
        PostMessageW(hwnd, WM_USER + 4, 0, reinterpret_cast<LPARAM>(_strdup(e.c_str())));
    };
    st->backend = CreateDefaultVideoBackend(std::move(cb));
    OpenSourceAt(st, st->source_index);
    SetForegroundWindow(st->hwnd);
    (void)g_player;
}

} // namespace ttplayer::video
