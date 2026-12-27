// HLS 协议插件（编译为 video\protocols\video_protocol_hls.dll）
//
// 把 m3u8（点播/直播，含 AES-128 与 fMP4/CMAF）摊平成 Media Foundation
// 能直接播的本地字节流：DLL 内起 127.0.0.1 随机端口代理，向播放器输出
// http://127.0.0.1:<port>/stream.ts ——
//   · 点播（有 #EXT-X-ENDLIST）：并发探测每片长度 → 输出带精确
//     Content-Length 的顺序流，支持 Range 请求（进度条可拖）；
//   · 直播 / 探测失败：chunked 无限流（等同网络广播流）；
//   · 分片后台并发预取（首片就绪即开播，边下边播），AES-128 在代理层
//     解密（BCrypt + PKCS7 去填充），播放器拿到的永远是明文；
//   · fMP4/CMAF（#EXT-X-MAP）：init 段 + 各分片（moof/mdat）原样顺序
//     拼接；fMP4 内容请求 /stream.ts 时 302 到 /stream.mp4，让 MF 按
//     扩展名/重定向目标选对解封装器，TS 路径保持原样不变；
//   · 诊断日志：环境变量 TTPLAYER_HLS_LOG 有值时，解析/取 key/分片校验
//     失败等诊断追加到 <插件所在目录>\..\video\hls_fail.log。
//
// 线程模型：accept 线程（listener 关闭即退）、连接线程（每连接一个，
// detach + shared_ptr 保活）、初始化线程、预取调度线程、下载线程×4。
// VPClose：置 stop → 关 listener → notify_all → join 全部可 join 线程。

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <nlohmann/json.hpp>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "ttplayer/video/video_protocol_api.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")
// x86 下 WINAPI(stdcall) 会被修饰成 _ttpGetVideoProtocol@4，
// 用链接器别名额外导出契约要求的纯名，否则主程序 GetProcAddress 找不到。
#pragma comment(linker, "/EXPORT:ttpGetVideoProtocol=_ttpGetVideoProtocol@4")

namespace {

// 单个 HTTP 响应上限：大于 64MB 的分片/列表视为异常，直接拒绝。
// 放在文件前部供 HttpGet 使用；缓存字节预算在下方缓存区定义。
constexpr std::uint64_t kMaxSegmentBytes =
    64ULL * 1024ULL * 1024ULL;

// ───────────────────────── 字符串工具 ─────────────────────────

std::wstring AsciiToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                                      static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                        &w[0], n);
    return w;
}

std::string WideToAscii(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(),
                                      static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                        &s[0], n, nullptr, nullptr);
    return s;
}

std::string JoinUrl(const std::string& base, const std::string& ref) {
    if (ref.empty()) return base;
    if (ref.rfind("http://", 0) == 0 || ref.rfind("https://", 0) == 0) return ref;
    if (ref.rfind("//", 0) == 0) {
        const size_t p = base.find("://");
        return p == std::string::npos ? ref : base.substr(0, p) + ":" + ref;
    }
    std::string b = base;
    const size_t q = b.find('?');
    if (q != std::string::npos) b = b.substr(0, q);
    if (ref[0] == '/') {
        const size_t p = b.find("://");
        const size_t slash =
            p == std::string::npos ? std::string::npos : b.find('/', p + 3);
        return slash == std::string::npos ? b + ref : b.substr(0, slash) + ref;
    }
    const size_t slash = b.rfind('/');
    return (slash == std::string::npos ? b : b.substr(0, slash + 1)) + ref;
}

// ───────────────────────── 运行期诊断日志 ─────────────────────────
// 环境变量 TTPLAYER_HLS_LOG 有值时启用：把诊断追加写到
// 「插件所在目录\..\video\hls_fail.log」（与 protocol_web.cpp 的
// AppendProtoFailLog 同族算法：按模块路径取目录再拼），无值时零开销直返。

HMODULE g_this_module = nullptr;   // DllMain 记录，用于定位插件目录

std::wstring HlsFailLogPath() {
    wchar_t mod[MAX_PATH]{};
    if (!g_this_module ||
        !GetModuleFileNameW(g_this_module, mod, MAX_PATH))
        return {};
    const std::wstring p(mod);
    const size_t s = p.find_last_of(L"\\/");
    if (s == std::wstring::npos) return {};
    return p.substr(0, s) + L"\\..\\video\\hls_fail.log";
}

bool HlsLogEnabled() {
    static const bool on = [] {
        wchar_t buf[8]{};
        // 返回 >0（含值过长）即视为环境变量存在
        return GetEnvironmentVariableW(L"TTPLAYER_HLS_LOG", buf,
                                       static_cast<DWORD>(sizeof(buf) /
                                                          sizeof(buf[0]))) > 0;
    }();
    return on;
}

std::mutex g_hls_log_mtx;

// 落盘一行（带时间戳，追加）。任何等级都会调它；文件超过 256KB 时先滚一档
// 到 hls_fail.log.old，避免长时间运行无限增长。
void WriteHlsLogLine(const char* msg) {
    const std::wstring path = HlsFailLogPath();
    if (path.empty()) return;
    WIN32_FILE_ATTRIBUTE_DATA fi{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fi) &&
        fi.nFileSizeHigh == 0 && fi.nFileSizeLow > 256 * 1024) {
        std::wstring old = path + L".old";
        MoveFileExW(path.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    char stamp[64]{};
    SYSTEMTIME t{};
    GetLocalTime(&t);
    std::snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d %02d:%02d:%02d",
                  t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::lock_guard<std::mutex> lk(g_hls_log_mtx);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"ab") != 0 || !f) return;
    std::fprintf(f, "%s %s", stamp, msg);
    std::fclose(f);
}

// 追加一行带时间戳的诊断（fmt 需自带换行）。仅在 TTPLAYER_HLS_LOG
// 有值时落盘；多线程各写各的整行，fopen-append 保证不交叉。
void DBG(const char* fmt, ...) {
    if (!HlsLogEnabled()) return;
    char msg[1024]{};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    WriteHlsLogLine(msg);
}

// 失败级日志：**不受开关限制、始终落盘**（用户要求「播不了的源要留 log 分析」）。
void ErrLog(const char* fmt, ...) {
    char msg[1024]{};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    WriteHlsLogLine(msg);
}

// ───────────────────────── WinHTTP ─────────────────────────

struct HttpResult {
    bool ok = false;
    DWORD status = 0;
    std::vector<std::uint8_t> body;
    std::wstring final_url;
};

bool IsRedirect(DWORD s) {
    return s == 301 || s == 302 || s == 303 || s == 307 || s == 308;
}

// 打开一个 GET 请求（含 https 证书宽容设置）。返回 null = 失败。
HINTERNET OpenGetRequest(HINTERNET con, const std::wstring& path, bool https,
                         const char* range_header) {
    HINTERNET req = WinHttpOpenRequest(con, L"GET", path.c_str(), nullptr,
                                       WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       https ? WINHTTP_FLAG_SECURE : 0);
    if (!req) return nullptr;
    if (https) {
        DWORD flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                      SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                      SECURITY_FLAG_IGNORE_CERT_DATE_INVALID |
                      SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;
        WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &flags,
                         sizeof(flags));
    }
    if (range_header) {
        std::wstring h = AsciiToWide(range_header);
        WinHttpAddRequestHeaders(req, h.c_str(),
                                 static_cast<DWORD>(-1),
                                 WINHTTP_ADDREQ_FLAG_ADD);
    }
    return req;
}

// 播放列表/分片地址里可能出现未编码的中文（如 .../hls/峡谷.m3u8）。WinHTTP
// 的请求行必须是 ASCII，直接把宽字符塞进去会失败（表现为「拉取 m3u8 播放列表
// 失败」）。这里按 UTF-8 把非 ASCII 字节转成 %XX，与浏览器行为一致。
std::wstring EscapeNonAsciiUrl(const std::wstring& url) {
    static const char* kHex = "0123456789ABCDEF";
    const std::string utf8 = WideToAscii(url);
    std::string out;
    out.reserve(utf8.size() + 16);
    for (unsigned char c : utf8) {
        if (c >= 0x80) {
            out += '%';
            out += kHex[(c >> 4) & 0xF];
            out += kHex[c & 0xF];
        } else {
            out += static_cast<char>(c);
        }
    }
    return AsciiToWide(out);
}

// 解析相对重定向 Location（支持 //host/x、/x、../x、sub/x 以及完整 URL）。
std::wstring HlsResolveRedirect(const std::wstring& cur_url, const std::wstring& loc_in) {
    std::wstring loc = loc_in;
    while (!loc.empty() && (loc.front() == L' ' || loc.front() == L'\t')) loc.erase(loc.begin());
    if (loc.rfind(L"http://", 0) == 0 || loc.rfind(L"https://", 0) == 0) return loc;
    const size_t sp = cur_url.find(L"://");
    if (sp == std::wstring::npos) return {};
    const std::wstring scheme = cur_url.substr(0, sp);
    const size_t auth_start = sp + 3;
    const size_t slash_pos = cur_url.find(L'/', auth_start);
    const std::wstring origin = slash_pos == std::wstring::npos ? cur_url : cur_url.substr(0, slash_pos);
    if (loc.rfind(L"//", 0) == 0) return scheme + L":" + loc;
    std::wstring full;
    if (!loc.empty() && loc[0] == L'/') {
        full = origin + loc;
    } else {
        std::wstring base_path = slash_pos == std::wstring::npos ? L"/" : cur_url.substr(slash_pos);
        const size_t q = base_path.find_first_of(L"?#");
        if (q != std::wstring::npos) base_path.resize(q);
        const size_t last_s = base_path.find_last_of(L'/');
        const std::wstring dir = last_s == std::wstring::npos ? L"/" : base_path.substr(0, last_s + 1);
        full = origin + dir + loc;
    }
    // 规范化路径里的 ./ 与 ../
    const size_t fp = full.find(L"://");
    if (fp == std::wstring::npos) return full;
    const size_t p_start = full.find(L'/', fp + 3);
    if (p_start == std::wstring::npos) return full;
    const size_t p_end = full.find_first_of(L"?#", p_start);
    const std::wstring path_part = full.substr(p_start, p_end == std::wstring::npos ? std::wstring::npos : p_end - p_start);
    std::wstring suffix = p_end == std::wstring::npos ? L"" : full.substr(p_end);
    std::vector<std::wstring> segs;
    size_t pos = 0;
    while (pos <= path_part.size()) {
        size_t sl = path_part.find(L'/', pos);
        if (sl == std::wstring::npos) sl = path_part.size();
        std::wstring seg = path_part.substr(pos, sl - pos);
        if (seg == L"..") { if (!segs.empty()) segs.pop_back(); }
        else if (!seg.empty() && seg != L".") segs.push_back(seg);
        if (sl == path_part.size()) break;
        pos = sl + 1;
    }
    std::wstring norm = L"/";
    for (size_t i = 0; i < segs.size(); ++i) { if (i) norm += L'/'; norm += segs[i]; }
    return full.substr(0, p_start) + norm + suffix;
}

bool HttpGetRaw(const std::wstring& url_in, const std::wstring& user_agent,
                const std::wstring& referer, int timeout_ms, HttpResult* out,
                bool no_proxy,
                const std::map<std::wstring, std::wstring>* extra_headers = nullptr) {
    out->ok = false;
    out->status = 0;
    out->body.clear();
    out->final_url = url_in;

    std::wstring cur_url = url_in.substr(0, url_in.find(L'#'));
    for (int hop = 0; hop < 5; ++hop) {
        const std::wstring wurl = EscapeNonAsciiUrl(cur_url);
        URL_COMPONENTSW uc{};
        uc.dwStructSize = sizeof(uc);
        uc.dwHostNameLength = 1;
        uc.dwUrlPathLength = 1;
        uc.dwExtraInfoLength = 1;
        if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) return false;
        const bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
        const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
        std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
        if (uc.dwExtraInfoLength && uc.lpszExtraInfo)
            path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
        if (path.empty()) path = L"/";
        if (const size_t hf = path.find(L'#'); hf != std::wstring::npos) path.resize(hf);

        HINTERNET ses = WinHttpOpen(
            user_agent.empty()
                ? L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
                  L"(KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36"
                : user_agent.c_str(),
            no_proxy ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses) return false;
        const int to = timeout_ms > 0 ? timeout_ms : 8000;
        WinHttpSetTimeouts(ses, to, to, to, to);

        HINTERNET con = WinHttpConnect(ses, host.c_str(),
                                       uc.nPort ? uc.nPort : (https ? 443 : 80), 0);
        if (!con) { WinHttpCloseHandle(ses); return false; }
        HINTERNET req = OpenGetRequest(con, path, https, nullptr);
        if (!req) {
            WinHttpCloseHandle(con);
            WinHttpCloseHandle(ses);
            return false;
        }
        // WinHttpSendRequest / AddRequestHeaders 的 lpstrHeaders 必须是完整 "Header: value\r\n"。
        // 以前直接把 referer 值塞进去等于没带 Referer（发成了名为 https 的畸形头）。
        std::wstring hdrs;
        if (!referer.empty()) hdrs += L"Referer: " + referer + L"\r\n";
        if (extra_headers) {
            for (const auto& kv : *extra_headers) {
                const std::wstring& k = kv.first;
                if (k.empty() || kv.second.empty()) continue;
                std::wstring kl = k;
                for (auto& ch : kl) ch = towlower(ch);
                if (kl == L"user-agent" || kl == L"referer" || kl == L"host" ||
                    kl == L"connection" || kl == L"content-length" || kl == L"range")
                    continue;
                hdrs += k + L": " + kv.second + L"\r\n";
            }
        }
        if (!hdrs.empty()) {
            WinHttpAddRequestHeaders(req, hdrs.c_str(), static_cast<DWORD>(-1),
                                     WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }
        DWORD pol = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &pol, sizeof(pol));
        const bool sent =
            WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                               WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(req, nullptr);
        if (!sent) {
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(con);
            WinHttpCloseHandle(ses);
            return false;   // status 保持 0：传输层失败，外层会走 no_proxy 回退
        }
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        if (IsRedirect(status)) {
            wchar_t loc[4096]{};
            DWORD ls = sizeof(loc);
            std::wstring next;
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                    loc, &ls, WINHTTP_NO_HEADER_INDEX) && ls > 2) {
                next = HlsResolveRedirect(cur_url, std::wstring(loc, (ls - 2) / sizeof(wchar_t)));
            }
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(con);
            WinHttpCloseHandle(ses);
            if (next.empty() || next == cur_url) return false;
            cur_url = next;
            out->final_url = cur_url;
            continue;
        }
        out->status = status;
        out->final_url = cur_url;
        bool done = false;
        if (status >= 200 && status < 300) {
            DWORD cl = 0, clsz = sizeof(cl);
            const bool have_cl = WinHttpQueryHeaders(
                req, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &cl, &clsz, WINHTTP_NO_HEADER_INDEX);
            if (have_cl) {
                if (cl > kMaxSegmentBytes) {
                    ErrLog("HTTPGET 响应过大 bytes=%lu url=%s\n",
                           static_cast<unsigned long>(cl), WideToAscii(url_in).substr(0, 200).c_str());
                    WinHttpCloseHandle(req);
                    WinHttpCloseHandle(con);
                    WinHttpCloseHandle(ses);
                    return false;
                }
                out->body.reserve(cl);
            }
            bool too_big = false;
            for (;;) {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(req, &avail) || !avail) break;
                std::vector<std::uint8_t> chunk(avail);
                DWORD got = 0;
                if (!WinHttpReadData(req, chunk.data(), avail, &got) || !got) break;
                chunk.resize(got);
                if (out->body.size() + got > kMaxSegmentBytes) { too_big = true; break; }
                out->body.insert(out->body.end(), chunk.begin(), chunk.end());
            }
            if (!too_big && !out->body.empty()) {
                out->ok = true;
                done = true;
            }
        }
        WinHttpCloseHandle(req);
        WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
        return done;
    }
    return false;
}

bool HttpGet(const std::wstring& url, const std::wstring& user_agent,
             const std::wstring& referer, int timeout_ms, HttpResult* out,
             bool no_proxy = false,
             const std::map<std::wstring, std::wstring>* extra_headers = nullptr) {
    if (HttpGetRaw(url, user_agent, referer, timeout_ms, out, no_proxy, extra_headers))
        return true;
    // 默认代理不可达（或代理出口 IP 被源站拒绝导致 status=0）→ 直连回退重试一次。
    if (!no_proxy) {
        if (HttpGetRaw(url, user_agent, referer, timeout_ms, out, true, extra_headers))
            return true;
    }
    // 若带 Referer 被 403 拒绝，部分 CDN 要求「无 Referer」访问 → 去 Referer 再试一次。
    if (out->status == 403 && !referer.empty()) {
        if (HttpGetRaw(url, user_agent, L"", timeout_ms, out, no_proxy, extra_headers))
            return true;
        if (!no_proxy && HttpGetRaw(url, user_agent, L"", timeout_ms, out, true, extra_headers))
            return true;
    }
    return false;
}

// 探测分片大小：Range: bytes=0-0 → 206 时取 Content-Range 的 total；
// 服务器不支持 range（200）时取 Content-Length。
bool HttpProbeSize(const std::wstring& url, const std::wstring& user_agent,
                   const std::wstring& referer, int timeout_ms,
                   std::uint64_t* size) {
    *size = 0;
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = 1;
    uc.dwUrlPathLength = 1;
    uc.dwExtraInfoLength = 1;
    if (!WinHttpCrackUrl(EscapeNonAsciiUrl(url).c_str(), 0, 0, &uc)) return false;
    const bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength && uc.lpszExtraInfo)
        path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (path.empty()) path = L"/";
    // TVBox 播放地址常带 `#集名` 片段（如 .../index.m3u8#第02集）。片段属于
    // 客户端语义，绝不能进请求行，否则服务端按字面路径找 → 404 播不了。
    if (const size_t hf = path.find(L'#'); hf != std::wstring::npos)
        path.resize(hf);

    HINTERNET ses = WinHttpOpen(
        // 真实 CDN（dytt/非凡/量子…）对非浏览器 UA 直接 403，默认必须是浏览器 UA。
        user_agent.empty()
            ? L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
              L"(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"
            : user_agent.c_str(),
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return false;
    const int to = timeout_ms > 0 ? timeout_ms : 8000;
    WinHttpSetTimeouts(ses, to, to, to, to);
    HINTERNET con = WinHttpConnect(
        ses, host.c_str(), uc.nPort ? uc.nPort : (https ? 443 : 80), 0);
    HINTERNET req = con ? OpenGetRequest(con, path, https, "Range: bytes=0-0\r\n")
                        : nullptr;
    bool ok = false;
    if (req) {
        const std::wstring ref_hdr =
            referer.empty() ? std::wstring() : (L"Referer: " + referer + L"\r\n");
        if (WinHttpSendRequest(
                req,
                ref_hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : ref_hdr.c_str(),
                ref_hdr.empty() ? 0 : static_cast<DWORD>(-1),
                WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(req, nullptr)) {
            DWORD status = 0, sz = sizeof(status);
            WinHttpQueryHeaders(
                req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                WINHTTP_NO_HEADER_INDEX);
            wchar_t cr[128]{};
            DWORD cs = sizeof(cr);
            if (status == 206 &&
                WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_RANGE,
                                    WINHTTP_HEADER_NAME_BY_INDEX, cr, &cs,
                                    WINHTTP_NO_HEADER_INDEX)) {
                // "bytes 0-0/TOTAL"
                const std::string s = WideToAscii(cr);
                const size_t slash = s.rfind('/');
                if (slash != std::string::npos) {
                    *size = std::strtoull(s.c_str() + slash + 1, nullptr, 10);
                    ok = *size > 0;
                }
            } else if (status == 200) {
                DWORD cl = 0, cls = sizeof(cl);
                if (WinHttpQueryHeaders(
                        req,
                        WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &cl, &cls,
                        WINHTTP_NO_HEADER_INDEX) && cl > 0) {
                    *size = cl;
                    ok = true;
                }
            }
        }
        WinHttpCloseHandle(req);
    }
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok;
}

// ───────────────────────── AES-128-CBC（BCrypt） ─────────────────────────

// AES IV 推导：显式 IV（EXT-X-KEY 的 IV=0x…，对其后所有分片生效）优先；
// 未给 IV 时按 RFC 8216 —— 该分片媒体序列号的 16 字节大端（低 8 字节）。
std::vector<std::uint8_t> DeriveIv(const std::vector<std::uint8_t>& explicit_iv,
                                   bool iv_explicit, int media_seq) {
    if (iv_explicit && explicit_iv.size() == 16) return explicit_iv;
    std::vector<std::uint8_t> iv(16, 0);
    const std::uint64_t s =
        static_cast<std::uint64_t>(static_cast<std::uint32_t>(media_seq));
    for (int b = 0; b < 8; ++b)
        iv[8 + b] = static_cast<std::uint8_t>((s >> (56 - b * 8)) & 0xFF);
    return iv;
}

// fMP4 特征：前 12 字节内 4 字节对齐位置出现 box 类型
// （ftyp/styp/moof/sidx/mdat/free/skip/prft/emsg/mfhd/moov）。
bool HasFmp4BoxSignature(const std::vector<std::uint8_t>& d) {
    static const char* kTypes[] = {"ftyp", "styp", "moof", "sidx", "mdat",
                                   "free", "skip", "prft", "emsg", "mfhd",
                                   "moov"};
    const size_t n = std::min<size_t>(d.size(), 12);
    for (size_t off = 0; off + 4 <= n; off += 4)
        for (const char* t : kTypes)
            if (std::memcmp(d.data() + off, t, 4) == 0) return true;
    return false;
}

// 部分站点给分片套一层 PNG/JPEG 外壳反盗链：文件是合法图片，真正的 TS 数据
// 追加在 IEND/EOI 之后（Content-Type 也是 image/png）。hls.js 不校验容器，
// 但我们的 0x47 校验会判失败 → 整片「响应体为空」。这里在解密后、校验前
// 找到 TS 同步起点并去掉外壳。
void StripImageWrapper(std::vector<std::uint8_t>* data) {
    if (!data || data->size() < 1024) return;
    const auto& d = *data;
    size_t from = 0;
    bool image = false;
    if (d.size() > 8 && d[0] == 0x89 && d[1] == 0x50 && d[2] == 0x4E &&
        d[3] == 0x47) {   // PNG: 找 IEND 块（len4+type4+data+crc4）
        for (size_t i = 8; i + 12 <= d.size() && i < 65536; ++i) {
            if (d[i] == 'I' && d[i + 1] == 'E' && d[i + 2] == 'N' &&
                d[i + 3] == 'D') {
                from = i + 12;
                break;
            }
        }
        image = true;
    } else if (d[0] == 0xFF && d[1] == 0xD8) {   // JPEG: 找 EOI
        for (size_t i = 2; i + 2 <= d.size() && i < (1u << 20); ++i) {
            if (d[i] == 0xFF && d[i + 1] == 0xD9) {
                from = i + 2;
                break;
            }
        }
        image = true;
    }
    if (!image) return;
    // 在图片尾部 64KB 内找连续 3 个 188 字节对齐的 0x47。
    size_t ts = std::string::npos;
    const size_t limit = std::min(d.size(), from + 65536);
    for (size_t off = from; off + 188 * 3 < d.size() && off < limit; ++off) {
        if (d[off] != 0x47) continue;
        if (d[off + 188] == 0x47 && d[off + 376] == 0x47) {
            ts = off;
            break;
        }
    }
    if (ts == std::string::npos) return;
    data->erase(data->begin(), data->begin() + static_cast<std::ptrdiff_t>(ts));
    DBG("SEG 去掉图片外壳：offset=%zu 后按 TS 处理\n", ts);
}

// 分片合法性按容器分流：fMP4（有 #EXT-X-MAP）必须是 box 序列；
// 否则当 TS 处理 —— 首字节 0x47 同步；无 MAP 但内容是 fMP4 的放行并提示
// （缺 init 段大概率解不开，交由 MF 报错，日志里能看到）。
bool ValidateSegment(bool expect_fmp4, const std::vector<std::uint8_t>& d) {
    if (d.empty()) return false;
    if (d[0] == 0x47) return true;   // TS 同步字节优先，绝不误杀 TS
    const bool sig = HasFmp4BoxSignature(d);
    if (expect_fmp4) {
        if (!sig)
            ErrLog("SEG 校验失败：fMP4 流但首字节不是 box（head=%02X %02X %02X %02X %02X %02X）\n",
                d.size() > 0 ? d[0] : 0, d.size() > 1 ? d[1] : 0,
                d.size() > 2 ? d[2] : 0, d.size() > 3 ? d[3] : 0,
                d.size() > 4 ? d[4] : 0, d.size() > 5 ? d[5] : 0);
        return sig;
    }
    if (sig) {
        DBG("SEG 提示：无 #EXT-X-MAP 但内容是 fMP4（缺少 init 段，可能无法解码）\n");
        return true;
    }
    ErrLog("SEG 校验失败：非 0x47 同步且非 fMP4（head=%02X %02X %02X %02X）\n",
        d[0], d.size() > 1 ? d[1] : 0, d.size() > 2 ? d[2] : 0,
        d.size() > 3 ? d[3] : 0);
    return false;
}

// 解密（BCrypt AES-128-CBC）。密文长度非 16 倍数时只解 16 的整倍数部分；
// 成功后做 PKCS7 去填充（末字节 p∈[1,16] 且末尾 p 字节全为 p 才剥离，
// 填充非法则保留全部解密字节——宁可留尾部垃圾也不截断有效数据）。
bool Aes128CbcDecrypt(const std::uint8_t key[16], const std::uint8_t iv[16],
                      std::vector<std::uint8_t>* data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE hkey = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) ==
            0 &&
        BCryptSetProperty(alg, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(
                              const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
                          sizeof(BCRYPT_CHAIN_MODE_CBC), 0) == 0 &&
        BCryptGenerateSymmetricKey(alg, &hkey, nullptr, 0,
                                   const_cast<PUCHAR>(key), 16, 0) == 0) {
        ULONG len = static_cast<ULONG>(data->size() / 16 * 16);
        if (len > 0) {
            if (len != data->size())
                DBG("AES 输入长度 %zu 非 16 倍数，按 %u 字节解密（尾部丢弃）\n",
                    data->size(), static_cast<unsigned>(len));
            std::vector<std::uint8_t> ivb(iv, iv + 16);
            NTSTATUS st = BCryptDecrypt(hkey, data->data(), len, nullptr,
                                        ivb.data(), 16, data->data(), len,
                                        &len, 0);
            ok = st == 0;
            DBG("AES bcrypt st=0x%08X len=%u in_size=%zu\n",
                static_cast<unsigned>(st), static_cast<unsigned>(len),
                data->size());
            if (ok) {
                // PKCS7 去填充（HLS AES-128 分片末尾必带 1..16 字节填充）
                if (len > 0) {
                    const std::uint8_t p = (*data)[len - 1];
                    if (p >= 1 && p <= 16) {
                        bool valid = true;
                        for (std::uint8_t i = 1; i <= p; ++i)
                            if ((*data)[len - i] != p) { valid = false; break; }
                        if (valid) {
                            len -= p;
                        } else {
                            DBG("AES PKCS7 填充非法（尾字节=%u），保留全部解密字节\n",
                                static_cast<unsigned>(p));
                        }
                    } else {
                        DBG("AES PKCS7 填充非法（尾字节=%u），保留全部解密字节\n",
                            static_cast<unsigned>(p));
                    }
                }
                data->resize(len);
            } else {
                data->clear();   // 解密失败：丢弃密文，调用方按失败处理
            }
        } else {
            ok = true;
        }
    } else {
        DBG("AES 初始化失败（BCrypt provider/key）\n");
    }
    if (hkey) BCryptDestroyKey(hkey);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

// ───────────────────────── 会话状态 ─────────────────────────

struct Segment {
    int index = 0;                 // 全局序号（MEDIA-SEQUENCE 对齐）
    std::string url;
    double duration = 0.0;
    std::atomic<int> state{0};     // 0 待取 1 下载中 2 就绪 3 失败
    int tries = 0;
    std::atomic<DWORD> dead_reset_tick{0};  // 上次因 state=3 耗尽触发刷新重试的时刻（防死循环）
    std::atomic<int> heal_count{0}; // 缓存逐出自愈次数：防止「下载成功→被逐出」无限循环
    std::uint64_t size = 0;        // 探测出的原始分片大小（0 未知）
    // 该分片生效的 EXT-X-KEY 快照（解析时记录，支持直播刷新时的 key 轮换）
    std::string key_uri;           // 绝对 key 地址；空 = 明文
    std::vector<std::uint8_t> iv;  // 显式 IV（16 字节；空 = 按媒体序列号推导）
    bool iv_explicit = false;
};

// 明文分片缓存（进程内，跨会话共用 index 命名空间，VPOpen 时清空）。
std::mutex g_cache_mtx;
std::map<int, std::shared_ptr<std::vector<std::uint8_t>>> g_cache;
std::uint64_t g_cache_bytes = 0;   // 仅在 g_cache_mtx 内读写
// ★ 持续缓冲水位（2026-11-27 用户需求「播放时一直缓冲、缓冲更多，网络卡顿
//   也能正常播」）。旧实现两个缺陷：
//   ① 下载线程按 index 从小到大下载、缓存满逐出最早片 → 下载快于播放时，
//      缓存里全是「很远的未来分片」，播放前沿附近的片反被逐出，
//      AheadReadySeconds 断流=0（下载越快缓冲显示越少，悖论）。
//   ② 固定 384 片（≈38min）对长片偏小。
//   现在：下载窗口领先播放前沿 kPrefetchWindow 片，缓存逐出**优先删播放
//   前沿之前的片**（已播过），保证前沿之后始终有满水位缓冲。
// ★ 2026-12-10 修正：预取窗口必须与 CachePut 的保护窗口一致。真机片长约
//   3s，旧值 600 片（1800s）远大于保护窗口 300 片（900s）：多下载的片会被
//   逐出，而 MF 仍按 served 预读去请求它们 → 后台反复自愈重下 → 即使
//   ahead_sec=600 也会在分片边界微卡。300 片按当前 ≈0.8MB/片约 240MB，
//   正好落在 240MB 软预算内，既不撞硬上限裁剪，也能提供 ≈900s 缓冲。
constexpr int kPrefetchWindow = 300;             // 领先播放前沿 ≈900s（3s 片）
constexpr size_t kCacheSoftMax = 768;            // 片数软上限：优先回收前沿之前的已播片
constexpr size_t kCacheHardMax = 1536;           // 片数硬上限：只有到极限才裁剪远未来片
// ★ 2026-12-08：片数上限在 32 位进程里并不可靠。实测一个 6.4s TS 分片常
//   2~4MB，600 片预取窗口就是 1.2~2.4GB，足以把 TTPlayer.exe（x86）的地址
//   空间吃光：hls_fail.log 从 2026-12-07 16:31 起持续刷 EXC download: bad
//   allocation，代理再也送不出下一片 → MF 收到 chunked 结束 → 宿主记
//   PLAYBACK end（pos=1575.6 / dur=5573）并重建；重建又触发大量连接，
//   AcceptLoop 创建 std::thread 失败抛 std::system_error（未捕获）→ 闪退。
//   缓存改为**字节预算**为准：240MB 软 / 384MB 硬，按 3Mbps 仍约 10~17 分钟
//   连续缓冲，远大于用户最初要求的 15s，也不会再撞 2GB 天花板。
constexpr std::uint64_t kCacheBytesSoft =
    240ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t kCacheBytesHard =
    384ULL * 1024ULL * 1024ULL;
// ★ 2026-12-10：下载锚点不能是 served（MF 预读前沿）。真机 pos=2063→2168
//   期间 served 恒 2167.5，预取跟着停住 → 前方就绪 109s→0 → 卡顿换源。
//   改为宿主上报的真实播放位置为锚点，并对 served 前方保留保底窗口。
constexpr int kBudgetLookahead = 48;   // 缓存硬上限时仍保留≈300s 前方水位
// ★ 流畅优先（2026-12-02）：缓存可以临时超限，但绝不能在播放前沿之后凿洞。
//   旧实现每下载一片就删一片「最大 index」，当本片恰好是最大时改删前一片——
//   那可能正是 MF 马上要读的片，导致 AheadReadySeconds 连续段在洞处断开，
//   ahead_sec 断崖下跌（真机 264→0 仅 30s，pos 才走 30s），随后 pct=0 →
//   宿主数据闸门冻结 → 重建 → 回退。宁可多占一点内存，也要保持前沿连续。
// 进程内最小播放前沿（多会话共享缓存时取最小，避免误删别的会话要用的片）。
std::atomic<int> g_play_frontier{-1};
// ★ 2026-12-09：真实播放位置对应的分片序号（宿主 250ms 上报）。
//   g_play_frontier 是「网络服务前沿」，会被 MF 预读推到片尾，不能当逐出
//   保护线；本变量由 host 上报的显示位置换算得到，只删它之前的片才安全。
//   -1 = 宿主未上报（旧宿主/旧 DLL），回退到 g_play_frontier 语义。
std::atomic<int> g_play_protect_index{-1};
// 缓存代次：换源时旧会话可能还在后台下载。VPOpen 会递增代次，旧会话的
// CachePut/CacheGet 全部丢弃，避免它的迟到分片污染新会话缓存。
std::atomic<std::uint64_t> g_cache_epoch{0};

void CacheReset() {
    std::lock_guard<std::mutex> lk(g_cache_mtx);
    g_cache.clear();
    g_cache_bytes = 0;
    g_play_frontier.store(-1);
    g_play_protect_index.store(-1);
    g_cache_epoch.fetch_add(1);
}

// 当前缓存字节数（供下载线程判断是否需要暂停预取，避免继续分配内存）。
std::uint64_t CacheBytes() {
    std::lock_guard<std::mutex> lk(g_cache_mtx);
    return g_cache_bytes;
}

// 删除一个缓存项并同步字节计数。调用方必须已持有 g_cache_mtx。
void CacheErase(std::map<int, std::shared_ptr<std::vector<std::uint8_t>>>::iterator it) {
    if (it == g_cache.end()) return;
    if (it->second) {
        const std::uint64_t n = it->second->size();
        g_cache_bytes = n > g_cache_bytes ? 0 : g_cache_bytes - n;
    }
    g_cache.erase(it);
}

void CachePut(int index, std::shared_ptr<std::vector<std::uint8_t>> data,
              std::uint64_t epoch) {
    std::lock_guard<std::mutex> lk(g_cache_mtx);
    if (epoch != g_cache_epoch.load()) return;   // 旧会话的迟到写入，丢弃
    if (!data || data->empty()) return;
    auto old = g_cache.find(index);
    if (old != g_cache.end()) CacheErase(old);
    const std::uint64_t incoming = data->size();
    g_cache[index] = std::move(data);
    g_cache_bytes += incoming;
    if (g_cache.size() <= kCacheSoftMax &&
        g_cache_bytes <= kCacheBytesSoft) return;
    if (g_cache.size() > kCacheHardMax ||
        g_cache_bytes > kCacheBytesHard) {
        ErrLog("CACHE hard-limit index=%d bytes=%llu count=%zu\n", index,
               static_cast<unsigned long long>(g_cache_bytes), g_cache.size());
    }

    // ① 优先回收「播放前沿之前」的已播片：这部分 MF 不会再读，删了最安全。
    //    ★ 必须同步把 g_play_frontier 抬到当前前沿：旧实现只在跳转时写前沿，
    //      正常播放时它永远停在首次跳转点（min 只会变小），于是随着播放推进
    //      已播片 index 反而 >= 卡住的前沿，① 一片都删不到，缓存一路涨到硬
    //      上限 → 触发 ② 裁远未来片 → 前沿断洞。这里在写入时顺带推进前沿。
    // ★ 2026-12-09 卡住根因：逐出保护线必须用「真实播放位置」而不是
    //   「网络服务前沿」。真机 pos=3834 但 served=5660（片尾），旧实现
    //   把 frontier 推到片尾 → 把正在播的片全删 → 自愈死循环 → 断流卡住。
    //   宿主上报了显示位置就用它；未上报（旧宿主）回退到原 served 语义。
    const int reported = g_play_protect_index.load();
    // 回看余量：seek 后 MF 常回退到更早的关键帧（真机 12s），这几片必须
    // 保留，否则 MF 一请求就 cache miss → 自愈重下 → 又被逐出 → 死循环。
    constexpr int kPlayLookback = 3;   // ≈18s
    // ★ 2026-12-10 修正（重要）：「① 回收已播片」与「② 硬上限裁剪远未来」
    //   是两条不同的线，绝不能共用。若把 g_play_frontier（MF 激进预读前沿，
    //   真机可到 5480s）当 ① 的删除线，就会把当前播放位置附近的片全删掉，
    //   现场表现是 ahead_sec 恒 0、只剩 1 片缓存、反复自愈（用户问
    //   「是否只缓存了一个段落」）。① 必须用真实播放位置 play_index-3。
    const int play_front = reported >= 0 ? std::max(0, reported - kPlayLookback)
                                         : g_play_frontier.load();
    // ② 的裁剪停止线要覆盖「网络服务前沿」：MF 已经请求过的分片不能删，
    //   否则 state=2 但 CacheGet miss → 自愈重下 → 再被裁剪 → heal 4/5/6
    //   放弃 → 断流（真机 15:12 index=607~721 自愈刷屏）。
    //   但 MF 会以 10 倍速把 served 推到片尾，无上限保护会撞 2GB 地址空间；
    //   因此只保护播放前方 kProtectAhead 片（≈600s / ≈240MB），
    //   更远的预读片允许裁剪，播放前沿附近始终保满。
    // 与预取窗口一致：下载多少就保护多少，避免"下载了但保护不到 → 裁剪 →
    // MF 请求时缓存 miss → 自愈重下 → 微卡顿"。
    constexpr int kProtectAhead = kPrefetchWindow;
    const int served_front = g_play_frontier.load();
    const int protect_front =
        reported >= 0
            ? std::max(play_front,
                       std::min(served_front, reported + kProtectAhead))
            : std::max(play_front, served_front);
    const auto at_soft = [&]() {
        return g_cache.size() <= kCacheSoftMax &&
               g_cache_bytes <= kCacheBytesSoft;
    };
    // ① 真实播放前沿之前的已播片：最安全，优先回收到软上限。
    if (play_front >= 0) {
        for (auto it = g_cache.begin(); it != g_cache.end();) {
            if (it->first >= play_front) break;   // 到播放前沿就停
            CacheErase(it++);
            if (at_soft()) return;
        }
    }
    if (at_soft()) return;

    // ② 硬上限裁剪（字节红线绝不虚设）：
    //    旧实现从最大 index 删，遇到「最大 index 也 <= protect_front」就立刻 break，
    //    结果 300 片全部在保护区里，硬上限 384MB 一次都删不动，实测涨到 918MB（32位 OOM）。
    //    现在：先裁 protect_front 之外的最远未来；若仍超硬上限，扩大裁剪到 play_front
    //    （真实播放位置）之后的所有分片，只保「正在播/刚播过的片」（<= play_front）不动。
    if (g_cache.size() <= kCacheHardMax &&
        g_cache_bytes <= kCacheBytesHard) return;
    while (!at_soft()) {
        auto it = g_cache.end();
        if (it == g_cache.begin()) break;
        --it;
        if (protect_front >= 0 && it->first <= protect_front + 1) break;
        CacheErase(it);
    }
    if (g_cache.size() > kCacheHardMax || g_cache_bytes > kCacheBytesHard) {
        while ((g_cache.size() > kCacheHardMax || g_cache_bytes > kCacheBytesHard) &&
               !g_cache.empty()) {
            auto it = g_cache.end();
            --it;
            // 绝不删当前播放位置 play_front 及之前已播的片（保护真实画面前沿）
            if (play_front >= 0 && it->first <= play_front) break;
            CacheErase(it);
        }
        ErrLog("CACHE hard-trim enforced bytes=%llu count=%zu play_front=%d\n",
               static_cast<unsigned long long>(g_cache_bytes), g_cache.size(), play_front);
    }
}

std::shared_ptr<std::vector<std::uint8_t>> CacheGet(int index,
                                                    std::uint64_t epoch) {
    std::lock_guard<std::mutex> lk(g_cache_mtx);
    if (epoch != g_cache_epoch.load()) return nullptr;  // 旧会话不得读新缓存
    auto it = g_cache.find(index);
    return it == g_cache.end() ? nullptr : it->second;
}

struct HlsState : std::enable_shared_from_this<HlsState> {
    std::wstring origin;               // 原始 URL（master 或媒体列表）
    std::wstring media_url;            // 真实媒体列表地址
    std::wstring user_agent, referer;
    std::map<std::wstring, std::wstring> extra_headers;  // Origin/Cookie/自定义头（来自 options JSON）
    int timeout_ms = 8000;

    std::mutex mtx;
    std::condition_variable cv;
    std::vector<std::shared_ptr<Segment>> segs;
    // AES-128 key 缓存：key_uri(绝对) → 16 字节 key（受 mtx 保护）
    std::map<std::string, std::vector<std::uint8_t>> keys;
    std::atomic<bool> any_encrypted{false};    // 任一分片/init 受 AES 加密

    // fMP4/CMAF（#EXT-X-MAP）：init 段在 list_ready 前取好，输出时
    // init 段字节 + 各分片字节顺序拼接（ExoPlayer/CMAF 同款拼法）。
    std::atomic<bool> is_fmp4{false};
    std::string init_url;                      // 绝对地址（setup 线程写，之后只读）
    std::shared_ptr<std::vector<std::uint8_t>> init_data;  // 同上，list_ready 前就绪
    std::uint64_t init_size = 0;               // init 段字节数（计入总长前缀）

    std::atomic<bool> live{false};
    std::atomic<bool> list_ready{false};
    bool list_failed = false;
    std::wstring error;

    std::atomic<bool> stop{false};
    std::uint64_t epoch = 0;                 // 会话所属缓存代次（VPOpen 赋值）
    std::atomic<int> served_index{-1};       // 网络服务前沿（最近被请求的分片）
    std::atomic<int> want_index{-1};         // ServeChunked/WaitSegReady 当前正在等的分片（最高优先级下载）
    std::atomic<DWORD> last_url_refresh{0};  // 点播签名 URL 刷新节流
    // ★ 2026-12-09：MF 会以远超播放速度预读本地代理流（真机 pos=3834 但
    //   served 一路冲到 5660=片尾）。旧代码把 served 当「播放前沿」，于是
    //   缓存逐出删掉正在播的片、AheadReadySeconds 从片尾往后数=0 → 自愈
    //   死循环 + 数据闸门冻结 → 断流/重建/换源。这里单独记录宿主上报的
    //   真实显示位置（秒），供逐出与缓冲统计使用；-1 = 宿主尚未上报，
    //   回退到 served 语义（兼容旧宿主）。
    std::atomic<double> play_pos_sec{-1.0};
    std::atomic<int> play_index{-1};          // 由 play_pos_sec 换算的分片序号
    // 宿主 /s/<秒>/<tick>/stream.ts 的 tick：每次跳转都不同。
    // MF 重连会复用同一个 URL（tick 不变），宿主主动 seek 会换 tick。
    // 据此区分「重连（前沿只能前进）」与「跳转（前沿必须重置到新起点）」。
    std::atomic<unsigned long long> seek_gen{0};
    std::atomic<bool> sizes_probed{false};
    std::atomic<bool> sizes_ok{false};
    std::atomic<std::uint64_t> total_size{0};

    SOCKET listener = INVALID_SOCKET;
    int port = 0;
    std::thread accept_th, setup_th, sched_th;
    std::vector<std::thread> workers;

    ~HlsState() {
        if (listener != INVALID_SOCKET) closesocket(listener);
    }

    // 按全局序号（而非向量位置）查找：MEDIA-SEQUENCE≠0 时位置与序号错位，
    // 缓存键与 served_index 都用全局序号，这里必须对齐。
    std::shared_ptr<Segment> FindSegUnlocked(int index) {
        if (index < 0) return nullptr;
        for (auto& s : segs)
            if (s && s->index == index) return s;
        return nullptr;
    }
    std::shared_ptr<Segment> FindSeg(int index) {
        std::lock_guard<std::mutex> lk(mtx);
        return FindSegUnlocked(index);
    }

    void Fail(const wchar_t* msg) {
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (error.empty()) error = msg;
            list_failed = true;
            cv.notify_all();
        }
        ErrLog("FAIL %s\n",
               WideToAscii(msg).c_str());   // 解析/取 key/init 失败：始终落盘
    }
};

// 刷新点播播放列表中的分片 URL（更新过期预签名链接并复位失败段状态）。实现见 FetchPlaylist 之后。
bool RefreshVodPlaylistUrls(const std::shared_ptr<HlsState>& st, bool force);

// 等待分片就绪（会驱动 served_index 提示下载优先级）。返回明文数据。
std::shared_ptr<std::vector<std::uint8_t>> WaitSegReady(
    const std::shared_ptr<HlsState>& st, int index, int timeout_ms) {
    const int served = std::max(st->served_index.load(), index);
    st->served_index.store(served);
    st->want_index.store(index);
    // 同步全局播放前沿（缓存逐出据此保留前沿之后的预取片）。
    // ★ 2026-12-02 修正：旧代码用 min，前沿永远停在首次跳转点，播放前进时
    //   卡在旧值 → 已播片（index 已 >= 该值）删不掉 → 缓存撑爆 → 被迫裁前沿
    //   之后的片 → 缓冲倒退。改为跟随 served 单调前进； epochs 已隔离旧会话，
    //   不存在多会话误删。回退跳转由 ServeChunked 的 min 分支单独负责重置。
    for (;;) {
        int cur = g_play_frontier.load();       // CAS 需可写 expected
        const int next = cur < 0 ? served : std::max(cur, served);
        if (cur == next || g_play_frontier.compare_exchange_weak(cur, next))
            break;
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (st->stop.load()) return nullptr;
        if (auto data = CacheGet(index, st->epoch)) return data;
        auto seg = st->FindSeg(index);
        if (!seg) {
            // 直播窗口滑动可能把该片裁掉：视为不再可用
            ErrLog("SEG_WAIT 下滑裁掉 index=%d\n", index);
            return nullptr;
        }
        if (seg->state.load() == 3 && seg->tries >= 3) {
            // 预签名 URL 过期 / 短暂限流导致的 3 次耗尽不能直接判死刑：触发一次
            // m3u8 重新拉取换新签名 URL、复位 tries 后继续等到超时预算。
            // 每个分片 30s 内最多触发一次复位，避免真死链无限重试。
            const DWORD now = GetTickCount();
            const DWORD last = seg->dead_reset_tick.load();
            if (now - last > 30000 || last == 0) {
                seg->dead_reset_tick.store(now);
                ErrLog("SEG_WAIT 死片自愈刷新签名 URL index=%d tries=%d\n", index, seg->tries);
                RefreshVodPlaylistUrls(st, true);
                // 刷新后若仍是 state=3（URL 没变且源真死了），最多再给一轮重试
                std::lock_guard<std::mutex> lk2(st->mtx);
                auto curseg = st->FindSegUnlocked(index);
                if (curseg && curseg->state.load() == 3 && curseg->tries >= 3) {
                    curseg->tries = 0;
                    curseg->state.store(0);
                }
            } else {
                ErrLog("SEG_WAIT 分片失败耗尽 index=%d tries=%d url=%s\n", index,
                       seg->tries, seg->url.substr(0, 200).c_str());
                return nullptr;
            }
        }
        // 自愈：state=2（已下载）但缓存里没有 = 数据已被逐出（或跨会话
        // CacheReset 清掉）。把状态打回「待下载」让 DownloadLoop 重取。
        // ★ 2026-12-02 加次数上限：旧实现每次都打回 0，若下载成功又被逐出
        //   （逐出算法缺陷 / 多会话竞争），就 30s 循环 32 次，MF 拿不到数据、
        //   宿主数据闸门把进度冻死（真机 hls_fail.log）。连续 3 次仍拿不到
        //   就放弃等待，让 ServeChunked 断流、MF 重连重建，而不是原地死等。
        if (seg->state.load() == 2) {
            const int heals = seg->heal_count.fetch_add(1) + 1;
            if (heals > 3) {
                ErrLog("SEG_WAIT 自愈放弃 index=%d heal=%d（反复被逐出）\n",
                       index, heals);
                return nullptr;
            }
            ErrLog("SEG_WAIT 缓存逐出自愈 index=%d heal=%d 重新下载\n",
                   index, heals);
            seg->state.store(0);
        }
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            st->cv.notify_all();   // 唤醒下载线程补活
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ErrLog("SEG_WAIT 超时(%dms) index=%d state=%d tries=%d\n",
                   timeout_ms, index, seg->state.load(), seg->tries);
            return nullptr;
        }
        std::unique_lock<std::mutex> lk(st->mtx);
        st->cv.wait_for(lk, std::chrono::milliseconds(120));
    }
}

// ───────────────────────── 播放列表抓取与解析 ─────────────────────────

bool FetchPlaylist(const std::wstring& url, const HlsState* st,
                   std::string* out, std::wstring* final_url = nullptr) {
    HttpResult r;
    const bool got = HttpGet(url, st->user_agent, st->referer,
                             st->timeout_ms, &r, false, &st->extra_headers);
    if (final_url) *final_url = got && !r.final_url.empty() ? r.final_url : url;
    // 解析失败的源必须能复盘：记下确实是哪一跳、什么状态码/字节数。
    if (!got || r.body.empty()) {
        ErrLog("PLAYLIST 抓取失败 url=%s got=%d status=%u bytes=%zu\n",
               WideToAscii(url).substr(0, 200).c_str(),
               got ? 1 : 0, static_cast<unsigned>(r.status),
               r.body.size());
        return false;
    }
    if (r.body.size() > 4 * 1024 * 1024) {
        ErrLog("PLAYLIST 过大 bytes=%zu url=%s\n", r.body.size(),
               WideToAscii(url).substr(0, 200).c_str());
        return false;
    }
    out->assign(r.body.begin(), r.body.end());
    if (out->find("#EXTM3U") == std::string::npos) {
        ErrLog("PLAYLIST 非 m3u8 status=%u bytes=%zu head=%.120s\n",
               static_cast<unsigned>(r.status), r.body.size(),
               r.body.data());
        return false;
    }
    return true;
}

// 按需获取并缓存 AES-128 key。key 文件常见尾部换行（先裁空白）；也有源
// 直接给 32 位十六进制文本 key（解成 16 字节）。false = 获取/格式失败。
bool EnsureKey(const std::shared_ptr<HlsState>& st,
               const std::string& key_uri) {
    if (key_uri.empty()) return false;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (st->keys.count(key_uri)) return true;
    }
    HttpResult r;
    if (!HttpGet(AsciiToWide(key_uri), st->user_agent, st->referer,
                 st->timeout_ms, &r, false, &st->extra_headers)) {
        // ★ 2026-12-20「一直缓冲不播放」：JPJ 这类源的 EXT-X-KEY 地址带
        //   ip=<客户端IP> 绑定；系统代理出口 IP 不一致时服务器会直接断连
        //   （status=0），而 m3u8/分片不走代理或 IP 不敏感仍能成功。
        //   先按原参数试一次，失败后改直连（NO_PROXY）+ 不带 Referer 重试。
        HttpResult direct;
        if (HttpGet(AsciiToWide(key_uri), st->user_agent, L"",
                    st->timeout_ms, &direct, /*no_proxy=*/true) &&
            direct.ok) {
            r = std::move(direct);
        } else {
            ErrLog("KEY 获取失败 url=%s status=%u direct_status=%u\n",
                   key_uri.c_str(), static_cast<unsigned>(r.status),
                   static_cast<unsigned>(direct.status));
            return false;
        }
    }
    auto is_ws = [](std::uint8_t c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
               c == '\f' || c == '\v';
    };
    size_t b = 0, e = r.body.size();
    while (b < e && is_ws(r.body[b])) ++b;
    while (e > b && is_ws(r.body[e - 1])) --e;
    if (b || e != r.body.size()) r.body.erase(r.body.begin(),
                                              r.body.begin() + b);
    if (e - b != r.body.size()) r.body.resize(e - b);
    std::vector<std::uint8_t> key;
    if (r.body.size() == 16) {
        key = std::move(r.body);
    } else if (r.body.size() == 32) {
        auto hex = [](std::uint8_t c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        key.reserve(16);
        bool good = true;
        for (size_t i = 0; good && i < 32; i += 2) {
            const int hi = hex(r.body[i]), lo = hex(r.body[i + 1]);
            if (hi < 0 || lo < 0) good = false;
            else key.push_back(static_cast<std::uint8_t>(hi * 16 + lo));
        }
        if (!good) key.clear();
    }
    if (key.size() != 16) {
        DBG("KEY 长度/格式非法 size=%zu url=%s\n", r.body.size(),
            key_uri.c_str());
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        st->keys[key_uri] = key;
    }
    DBG("KEY ok url=%s\n", key_uri.c_str());
    return true;
}

// 解析出的单个分片，携带其生效的加密状态快照。
struct SegItem {
    int index = 0;
    std::string url;
    double duration = 0.0;
    std::string key_uri;              // 绝对 URI；空 = 明文
    std::vector<std::uint8_t> iv;     // 显式 16 字节 IV；空 = 按序号推导
    bool iv_explicit = false;
};

// #EXT-X-MAP（fMP4/CMAF 的 init 段）；key_* 为 MAP 标签处生效的加密状态。
struct MapInfo {
    bool present = false;
    std::string uri;                  // 绝对 URI
    std::string key_uri;
    std::vector<std::uint8_t> iv;
    bool iv_explicit = false;
};

// 取 EXT-X-* 行里的属性值：支持 URI="…" 引号形式与裸值形式。
std::string TagAttr(const std::string& ln, const std::string& name) {
    const size_t p = ln.find(name + "=");
    if (p == std::string::npos) return {};
    size_t v = p + name.size() + 1;
    if (v < ln.size() && ln[v] == '"') {
        const size_t e = ln.find('"', v + 1);
        return e == std::string::npos ? ln.substr(v + 1)
                                      : ln.substr(v + 1, e - v - 1);
    }
    const size_t e = ln.find(',', v);
    return e == std::string::npos ? ln.substr(v) : ln.substr(v, e - v);
}

// 解析媒体播放列表 → 分片列表（含每片的 key/IV 快照）+ #EXT-X-MAP 信息。
// EXT-X-KEY 随列表滚动更新（支持直播轮换与 METHOD=NONE 解除）。
bool ParseMediaPlaylist(const std::string& text, const std::string& base_url,
                        std::uint64_t* media_seq, bool* is_live,
                        MapInfo* map, std::vector<SegItem>* out) {
    *is_live = text.find("#EXT-X-ENDLIST") == std::string::npos;
    *map = MapInfo{};
    {
        const std::string tag = "#EXT-X-MEDIA-SEQUENCE:";
        const size_t p = text.find(tag);
        *media_seq = p == std::string::npos
                         ? 0
                         : std::strtoull(text.c_str() + p + tag.size(), nullptr, 10);
    }
    // 当前生效的 EXT-X-KEY 状态（其后的分片继承；METHOD=NONE 清除）
    std::string key_uri;
    std::vector<std::uint8_t> key_iv;
    bool key_iv_explicit = false;
    double pending = 0.0;
    std::istringstream ss(text);
    std::string ln;
    while (std::getline(ss, ln)) {
        while (!ln.empty() && (ln.back() == '\r' || ln.back() == '\n'))
            ln.pop_back();
        if (ln.empty()) continue;
        if (ln.rfind("#EXTINF:", 0) == 0) {
            const size_t comma = ln.find(',');
            const std::string num = ln.substr(
                8, comma == std::string::npos ? std::string::npos : comma - 8);
            pending = std::strtod(num.c_str(), nullptr);
            continue;
        }
        if (ln.rfind("#EXT-X-KEY:", 0) == 0) {
            const std::string method = TagAttr(ln, "METHOD");
            if (method.empty()) continue;   // 无 METHOD：按旧行为忽略本条
            if (method == "AES-128") {
                const std::string uri = TagAttr(ln, "URI");
                if (uri.empty()) {
                    DBG("EXT-X-KEY 缺少 URI，忽略本条：%s\n", ln.c_str());
                } else {
                    key_uri = JoinUrl(base_url, uri);   // 相对/绝对均在此补全
                }
                key_iv.clear();
                key_iv_explicit = false;
                const std::string iv = TagAttr(ln, "IV");
                if (iv.size() >= 34 && iv[0] == '0' &&
                    (iv[1] == 'x' || iv[1] == 'X')) {
                    key_iv.resize(16);
                    for (int i = 0; i < 16; ++i)
                        key_iv[i] = static_cast<std::uint8_t>(
                            std::strtoul(iv.substr(2 + i * 2, 2).c_str(),
                                         nullptr, 16));
                    key_iv_explicit = true;
                }
            } else if (method == "NONE") {
                key_uri.clear();
                key_iv.clear();
                key_iv_explicit = false;
            } else {
                // SAMPLE-AES 等不支持的方法：按明文走，分片校验会拦下并记日志
                DBG("不支持的加密方法 METHOD=%s，按明文处理\n", method.c_str());
                key_uri.clear();
                key_iv.clear();
                key_iv_explicit = false;
            }
            continue;
        }
        if (ln.rfind("#EXT-X-MAP:", 0) == 0) {
            const std::string uri = TagAttr(ln, "URI");
            if (uri.empty()) {
                DBG("EXT-X-MAP 缺少 URI：%s\n", ln.c_str());
                continue;
            }
            if (map->present) {
                // 直播中 init 切换（不支持）：仍用首个，日志留痕
                DBG("EXT-X-MAP 出现多次，仅用首个 init 段（新=%s 旧=%s）\n",
                    uri.c_str(), map->uri.c_str());
                continue;
            }
            if (ln.find("BYTERANGE=") != std::string::npos)
                DBG("EXT-X-MAP 带 BYTERANGE，按整个 init 文件下载：%s\n",
                    ln.c_str());
            map->present = true;
            map->uri = JoinUrl(base_url, uri);
            map->key_uri = key_uri;        // MAP 处生效的加密状态快照
            map->iv = key_iv;
            map->iv_explicit = key_iv_explicit;
            continue;
        }
        if (ln[0] == '#') continue;
        SegItem it;
        it.index = static_cast<int>(*media_seq + out->size());
        it.url = JoinUrl(base_url, ln);
        it.duration = pending;
        it.key_uri = key_uri;             // 每片继承当前 key/IV 快照
        it.iv = key_iv;
        it.iv_explicit = key_iv_explicit;
        out->push_back(std::move(it));
        pending = 0.0;
    }
    return !out->empty();
}

// ───────────────────────── 下载 / 调度 / 探测线程 ─────────────────────────

// 重新拉取播放列表，把新分片 URL（如 S3 X-Amz 预签名 URL）写回现有 Segment，
// 并复位 state=3 的失败段让 8 个下载线程重试。播放位置/缓存/state=2 就绪片完全不动。
bool RefreshVodPlaylistUrls(const std::shared_ptr<HlsState>& st, bool force) {
    if (!st || st->stop.load() || st->live.load()) return false;
    const DWORD now = GetTickCount();
    const DWORD min_gap = force ? 4000u : 90000u;
    for (;;) {
        DWORD prev = st->last_url_refresh.load();
        if (prev != 0 && now - prev < min_gap) return false;
        if (st->last_url_refresh.compare_exchange_weak(prev, now)) break;
    }
    std::wstring media_u = st->media_url.empty() ? st->origin : st->media_url;
    std::string text;
    std::wstring final_u;
    if (!FetchPlaylist(media_u, st.get(), &text, &final_u)) {
        if (media_u != st->origin && FetchPlaylist(st->origin, st.get(), &text, &final_u)) {
            media_u = st->origin;
        } else {
            ErrLog("PLAYLIST 点播刷新签名失败\n");
            return false;
        }
    }
    if (text.find("#EXT-X-STREAM-INF") != std::string::npos) {
        // origin 是 master 列表：取第一个子列表（分片签名更新在子列表里）
        std::string child;
        bool take = false;
        std::istringstream ss(text);
        std::string ln;
        while (std::getline(ss, ln)) {
            while (!ln.empty() && (ln.back() == '\r' || ln.back() == '\n')) ln.pop_back();
            if (ln.empty()) continue;
            if (take) { child = ln; break; }
            if (ln.rfind("#EXT-X-STREAM-INF", 0) == 0) take = true;
        }
        if (child.empty()) return false;
        const std::wstring sub = AsciiToWide(JoinUrl(final_u.empty() ? WideToAscii(media_u) : WideToAscii(final_u), child));
        if (!FetchPlaylist(sub, st.get(), &text, &final_u)) return false;
        media_u = sub;
    }
    std::vector<SegItem> items;
    std::uint64_t seq = 0;
    bool live = false;
    MapInfo map;
    if (!ParseMediaPlaylist(text, WideToAscii(final_u), &seq, &live, &map, &items) || live)
        return false;
    int updated = 0, revived = 0;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        std::map<int, const SegItem*> by_index;
        for (const auto& it : items) by_index[it.index] = &it;
        for (auto& s : st->segs) {
            if (!s) continue;
            auto it = by_index.find(s->index);
            if (it == by_index.end()) continue;
            const SegItem* ni = it->second;
            if (!ni->url.empty() && s->url != ni->url) {
                s->url = ni->url;
                s->key_uri = ni->key_uri;
                s->iv = ni->iv;
                s->iv_explicit = ni->iv_explicit;
                ++updated;
            }
            if (s->state.load() == 3) {
                s->tries = 0;
                s->state.store(0);
                ++revived;
            }
        }
        st->cv.notify_all();
    }
    DBG("PLAYLIST 点播URL刷新 updated=%d revived=%d\n", updated, revived);
    return updated > 0 || revived > 0;
}

// 下载一片（一次循环体）。异常统一由 DownloadLoop 捕获——协议插件运行在
// 播放器进程内，任何未捕获的 C++ 异常都会 std::terminate → abort →
// __fastfail，整个播放器闪退（真机 2026-12-07 15:29：ucrtbase 0xc0000409，
// fastfail code 7，栈里 ttp_v_hls + VCRUNTIME140 + winhttp，典型是分片较大
// 时 std::bad_alloc / 字符串 length_error 逃出线程边界）。
void DownloadStep(const std::shared_ptr<HlsState>& st) {
        std::shared_ptr<Segment> seg;
        int served = -1;
        int play = -1;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            served = st->served_index.load();
            play = st->play_index.load();
            // ★ 2026-12-10 缓存耗尽根因：旧实现以 served（MF 预读前沿）为
            //   下载锚点。真机 pos=2063→2168 期间 served 恒 2167.5，下载
            //   停在原地，前方就绪 109s→0 → 卡顿 → 换源。锚点改为宿主
            //   上报的真实播放位置，保证「边播边持续向后预加载」。
            const int anchor = play >= 0 ? play : served;
            // ★ 2026-12-10 17:22 卡顿根因：旧写 horizon = max(anchor+300,
            //   served+16)。served 是 MF 预读前沿，下载又跟着 served+16 走，
            //   形成「MF 多读 → 下载更多 → MF 再多读」的正反馈，真机 served
            //   被推到 6537s（index≈2057），远超播放位置 4760s（index≈1125）。
            //   随后硬上限裁剪 play+300 之后的片，MF 再请求就自愈重下，
            //   即使 ahead_sec=600 也会小卡。这里严格封顶：只补到
            //   max(播放前方 300 片, 已有 served)，不再跟着 served 往前跑。
            // ★ 2026-12-11 卡顿根因（第二次）：不能写 max(anchor+300, served+1)。
            //   served 每被 MF 多读一片就 +1，下载器又补 served+1，形成每次
            //   +1 的「跟随预读」慢速正反馈，几分钟后 served 仍会爬到片尾
            //   （真机 12-11 12:00 served=5641/5642，ahead 只剩 380s）。
            //   严格封顶在播放前方 kPrefetchWindow 片，绝不跟着 served 外扩。
            const int horizon = anchor >= 0 ? anchor + kPrefetchWindow
                                            : kPrefetchWindow;
            std::shared_ptr<Segment> older;   // 播放位置附近之前的补全（seek/回看）
            // ① 最高优先级：ServeChunked 正在 WaitSegReady 等待的分片。
            //    修复旧版「只看 play_index+300 窗口，MF 请求的片在窗口外就永远不下」
            //    导致 SEG_WAIT 30s 超时 state=0 tries=0 → 假 EOF 的根因。
            const int want = st->want_index.load();
            if (want >= 0) {
                for (auto& s : st->segs) {
                    if (!s || s->index != want) continue;
                    const int state = s->state.load();
                    if (state == 0 || (state == 3 && s->tries < 3)) { seg = s; break; }
                    break;
                }
            }
            // ② 真实播放位置附近的预取窗口
            if (!seg) {
                for (auto& s : st->segs) {
                    const int state = s->state.load();
                    if (state != 0 && !(state == 3 && s->tries < 3)) continue;
                    if (anchor >= 0 && s->index >= anchor &&
                        s->index < horizon) { seg = s; break; }
                    // 只回看播放位置之前 60 片以内的（不再从第 0 片把整部片补一遍）
                    if (anchor >= 0 && s->index < anchor &&
                        s->index >= anchor - 60 && !older) older = s;
                }
            }
            if (!seg) seg = older;
        }
        if (!seg) {
            std::unique_lock<std::mutex> lk(st->mtx);
            st->cv.wait_for(lk, std::chrono::milliseconds(200));
            return;
        }
        // 字节预算满时暂停「远未来」预取（32 位进程 OOM 防线），但播放
        // 前方 kBudgetLookahead 片与已服务过的片（自愈重下）必须继续补，
        // 否则就会出现「缓存用完后卡顿」。
        const std::uint64_t cached = CacheBytes();
        const int budget_anchor = play >= 0 ? play : served;
        if (cached >= kCacheBytesHard && budget_anchor >= 0 &&
            seg->index > budget_anchor + kBudgetLookahead &&
            seg->index > served) {
            std::unique_lock<std::mutex> lk(st->mtx);
            st->cv.wait_for(lk, std::chrono::milliseconds(200));
            return;
        }
        int expect = seg->state.load() == 0 ? 0 : 3;
        if (!seg->state.compare_exchange_strong(expect, 1)) return;
        seg->tries++;

        std::vector<std::uint8_t> data;
        bool ok = false;
        DWORD last_status = 0;
        std::string cur_url;
        for (int attempt = 0; attempt < 2 && !st->stop.load(); ++attempt) {
            { std::lock_guard<std::mutex> lk(st->mtx); cur_url = seg->url; }
            HttpResult r;
            if (HttpGet(AsciiToWide(cur_url), st->user_agent, st->referer,
                        st->timeout_ms, &r, false, &st->extra_headers) &&
                !r.body.empty()) {
                data = std::move(r.body);
                ok = true;
                break;
            }
            last_status = r.status;
            // 403/401 常见于预签名 URL 过期或防盗链 token 刷新：立即重拉 m3u8 换新 URL 再试。
            if ((last_status == 403 || last_status == 401) && attempt == 0) {
                RefreshVodPlaylistUrls(st, true);
                Sleep(100);
            } else {
                Sleep(150);
            }
        }
        std::string key_uri_snap;
        { std::lock_guard<std::mutex> lk(st->mtx); key_uri_snap = seg->key_uri; }
        DBG("DL pre seg=%d httpgot=%d bodysize=%zu key=%s url=%s\n",
            seg->index, (int)ok, data.size(),
            key_uri_snap.empty() ? "-" : key_uri_snap.c_str(),
            cur_url.c_str());
        if (ok && !key_uri_snap.empty()) {
            // AES-128：按分片解析时的 key/IV 快照解密（支持直播 key 轮换；
            // 显式 IV 优先，否则 = 该片媒体序列号 16 字节大端）
            if (!EnsureKey(st, key_uri_snap)) {
                ok = false;
            } else {
                std::vector<std::uint8_t> key;
                {
                    std::lock_guard<std::mutex> lk(st->mtx);
                    auto it = st->keys.find(key_uri_snap);
                    if (it != st->keys.end()) key = it->second;
                }
                if (key.size() != 16) {
                    ok = false;
                } else {
                    const std::vector<std::uint8_t> iv =
                        DeriveIv(seg->iv, seg->iv_explicit, seg->index);
                    ok = Aes128CbcDecrypt(key.data(), iv.data(), &data);
                }
            }
            DBG("DL seg=%d decrypt_ok=%d out=%zu ivx=%d\n",
                seg->index, (int)ok, data.size(), (int)seg->iv_explicit);
        }
        // 容器分流校验（解密之后）：fMP4 看 box 特征，TS 看 0x47 同步
        if (ok) StripImageWrapper(&data);
        if (ok && !ValidateSegment(st->is_fmp4.load(), data)) ok = false;
        if (ok && !data.empty()) {
            // 记录解密去填充后的真实长度，供本地代理按字节范围拼接。
            // 否则段边界字节错位 → TS 失同步（解码错误 / 周期性闪烁）。
            seg->size = data.size();
            CachePut(seg->index,
                     std::make_shared<std::vector<std::uint8_t>>(std::move(data)),
                     st->epoch);
            seg->state.store(2);
            // 自愈成功即清零累计次数：长片播放中偶发逐出后，不能让
            // heal_count 一路加到 4/5 导致后续真正的回放请求被「自愈放弃」。
            seg->heal_count.store(0);
            {  // 维护点播总大小（去填充后；fMP4 的 init 段计入首片之前）
                std::lock_guard<std::mutex> lk(st->mtx);
                std::uint64_t t = st->init_size;
                for (auto& s : st->segs)
                    if (s) t += s->size;
                st->total_size.store(t);
            }
        } else {
            DBG("DL seg=%d 下载/解密/校验失败（tries=%d）\n",
                seg->index, seg->tries);
            seg->state.store(3);
        }
        st->cv.notify_all();
}

void DownloadLoop(std::shared_ptr<HlsState> st) {
    while (!st->stop.load()) {
        try {
            DownloadStep(st);
        } catch (const std::exception& e) {
            ErrLog("EXC download: %s\n", e.what());
            Sleep(300);
        } catch (...) {
            ErrLog("EXC download: unknown\n");
            Sleep(300);
        }
    }
}

void ScheduleLoop(std::shared_ptr<HlsState> st) {
    DWORD last_refresh = 0;
    while (!st->stop.load()) {
        try {
        if (!st->live.load() && st->list_ready.load() &&
            GetTickCount() - last_refresh > 90000) {
            // 点播带签名参数（X-Amz / Expires）的源，定期换新 URL，防长播放/跨天续播签名过期。
            bool has_signed = false;
            { std::lock_guard<std::mutex> lk(st->mtx);
              if (!st->segs.empty() && st->segs.front()) {
                  std::string u = st->segs.front()->url;
                  for (auto& ch : u) ch = tolower(static_cast<unsigned char>(ch));
                  has_signed = u.find("x-amz-") != std::string::npos || u.find("expires=") != std::string::npos;
              } }
            if (has_signed) RefreshVodPlaylistUrls(st, true);
            last_refresh = GetTickCount();
        }
        if (st->live && st->list_ready.load() &&
            GetTickCount() - last_refresh > 6000) {
            last_refresh = GetTickCount();
            std::string text;
            if (FetchPlaylist(st->media_url, st.get(), &text)) {
                std::vector<SegItem> items;
                std::uint64_t seq = 0;
                bool live = false;
                MapInfo map;
                if (ParseMediaPlaylist(text, WideToAscii(st->media_url), &seq,
                                       &live, &map, &items)) {
                    {
                        std::lock_guard<std::mutex> lk(st->mtx);
                        for (auto& it : items) {
                            bool exists = false;
                            for (auto& s : st->segs)
                                if (s && s->index == it.index) {
                                    exists = true;
                                    break;
                                }
                            if (exists) continue;
                            // 按序追加：绝不按序号 resize 开洞（MEDIA-SEQUENCE≠0
                            // 时按位置开洞会产生空指针并错位缓存键）
                            auto s = std::make_shared<Segment>();
                            s->index = it.index;
                            s->url = it.url;
                            s->duration = it.duration;
                            s->key_uri = it.key_uri;      // 新片带自己的 key 快照
                            s->iv = it.iv;
                            s->iv_explicit = it.iv_explicit;
                            st->segs.push_back(std::move(s));
                        }
                        st->cv.notify_all();
                    }
                    if (map.present && st->is_fmp4.load() &&
                        map.uri != st->init_url)
                        DBG("直播刷新：EXT-X-MAP 变化，仍用首个 init（%s）\n",
                            st->init_url.c_str());
                }
            }
        }
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            st->cv.notify_all();
        }
        Sleep(120);
        } catch (const std::exception& e) {
            ErrLog("EXC schedule: %s\n", e.what());
            Sleep(500);
        } catch (...) {
            ErrLog("EXC schedule: unknown\n");
            Sleep(500);
        }
    }
}

// 点播：并发探测全部分片大小 → range 模式可用
void ProbeSizes(std::shared_ptr<HlsState> st) {
    std::vector<std::shared_ptr<Segment>> snapshot;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        snapshot = st->segs;
    }
    std::atomic<size_t> cursor{0};
    std::atomic<bool> any_fail{false};
    auto worker = [&]() {
        try {
            for (;;) {
                const size_t i = cursor.fetch_add(1);
                if (i >= snapshot.size() || st->stop.load() || any_fail.load())
                    return;
                auto& seg = snapshot[i];
                if (auto d = CacheGet(seg->index, st->epoch)) {
                    seg->size = d->size();
                    continue;
                }
                std::uint64_t sz = 0;
                if (HttpProbeSize(AsciiToWide(seg->url), st->user_agent,
                                  st->referer, st->timeout_ms, &sz)) {
                    seg->size = sz;
                } else {
                    DBG("PROBE fail url=%s（回退 chunked 顺序流）\n",
                        seg->url.c_str());
                    any_fail.store(true);
                    return;
                }
            }
        } catch (const std::exception& e) {
            ErrLog("EXC probe: %s\n", e.what());
            any_fail.store(true);
        } catch (...) {
            ErrLog("EXC probe: unknown\n");
            any_fail.store(true);
        }
    };
    std::vector<std::thread> pool;
    for (int i = 0; i < 6; ++i) pool.emplace_back(worker);
    for (auto& t : pool) t.join();
    if (!any_fail.load() && !st->stop.load()) {
        // fMP4 的 init 段在 setup 已下载（init_size 就绪），计入首片之前
        std::uint64_t total = st->init_size;
        std::lock_guard<std::mutex> lk(st->mtx);
        for (auto& s : st->segs)
            if (s) total += s->size;
        st->total_size.store(total);
        st->sizes_ok.store(true);
    }
    st->sizes_probed.store(true);
    st->cv.notify_all();
}

// 初始化线程：master → 媒体列表 → key → 启动下载/调度/探测
void SetupThread(std::shared_ptr<HlsState> st) {
    try {
    // 解析 master：收集全部变体（URL + BANDWIDTH），按「≤3Mbps 中最高 →
    // 更高码率升序」排序后逐个尝试；某个子流抓取/解析失败自动回退下一个。
    // 旧实现只取第一个子列表，子流 403/空列表就直接判死。
    struct Variant { std::wstring url; long long bw = -1; };
    std::vector<Variant> queue;
    queue.push_back({st->origin, -1});
    std::vector<SegItem> items;
    std::uint64_t seq = 0;
    bool live = false;
    MapInfo map;
    std::wstring media_url;
    bool parsed = false;
    std::string last_err;
    for (int hops = 0; !queue.empty() && !parsed && hops < 8; ++hops) {
        if (st->stop.load()) break;
        const Variant v = queue.front();
        queue.erase(queue.begin());
        std::string t;
        std::wstring fu;
        if (!FetchPlaylist(v.url, st.get(), &t, &fu)) {
            last_err = "拉取 m3u8 失败";
            continue;
        }
        if (t.find("#EXT-X-STREAM-INF") != std::string::npos) {
            std::vector<Variant> vars;
            std::istringstream ss(t);
            std::string ln;
            long long bw = -1;
            const std::string base = WideToAscii(fu.empty() ? v.url : fu);
            while (std::getline(ss, ln)) {
                while (!ln.empty() && (ln.back() == '\r' || ln.back() == '\n'))
                    ln.pop_back();
                if (ln.empty()) continue;
                if (ln.rfind("#EXT-X-STREAM-INF", 0) == 0) {
                    bw = -1;
                    const size_t bp = ln.find("BANDWIDTH=");
                    if (bp != std::string::npos)
                        bw = _atoi64(ln.c_str() + bp + 10);
                    continue;
                }
                if (ln[0] == '#') continue;
                const size_t a = ln.find_first_not_of(" \t");
                const size_t b = ln.find_last_not_of(" \t");
                if (a == std::string::npos) continue;
                const std::string child = ln.substr(a, b - a + 1);
                vars.push_back({AsciiToWide(JoinUrl(base, child)), bw});
                bw = -1;
            }
            if (vars.empty()) { last_err = "主列表无子流"; continue; }
            std::stable_sort(vars.begin(), vars.end(),
                             [](const Variant& a, const Variant& b) {
                                 auto rank = [](long long x) {
                                     if (x < 0) return 2;
                                     return x <= 3000000 ? 0 : 1;
                                 };
                                 const int ra = rank(a.bw), rb = rank(b.bw);
                                 if (ra != rb) return ra < rb;
                                 if (ra == 0) return a.bw > b.bw;
                                 return a.bw < b.bw;
                             });
            queue.insert(queue.begin(), vars.begin(), vars.end());
            continue;
        }
        const std::wstring base = fu.empty() ? v.url : fu;
        if (!ParseMediaPlaylist(t, WideToAscii(base), &seq, &live, &map,
                                &items) || items.empty()) {
            last_err = "m3u8 里没有可用的分段";
            continue;
        }
        media_url = base;
        parsed = true;
    }
    if (!parsed || st->stop.load()) {
        ErrLog("SETUP 播放列表失败: %s\n", last_err.c_str());
        st->Fail(L"拉取 m3u8 播放列表失败（网络或地址无效）");
        return;
    }
    st->media_url = media_url;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        st->segs.resize(items.size());
        for (size_t i = 0; i < items.size(); ++i) {
            auto s = std::make_shared<Segment>();
            s->index = items[i].index;
            s->url = items[i].url;
            s->duration = items[i].duration;
            s->key_uri = items[i].key_uri;
            s->iv = items[i].iv;
            s->iv_explicit = items[i].iv_explicit;
            st->segs[i] = s;
        }
        st->live.store(live);
        st->cv.notify_all();
    }

    // ---- fMP4/CMAF：#EXT-X-MAP 的 init 段（list_ready 前取好）----
    // 输出 = init 字节 + 各分片字节顺序拼接（moof/mdat 本身可拼接）。
    if (map.present) {
        st->is_fmp4.store(true);
        st->init_url = map.uri;
        HttpResult r;
        if (!HttpGet(AsciiToWide(map.uri), st->user_agent, st->referer,
                     st->timeout_ms, &r) || r.body.empty()) {
            st->Fail(L"init 段（#EXT-X-MAP）下载失败");
            return;
        }
        std::vector<std::uint8_t> data = std::move(r.body);
        if (!map.key_uri.empty()) {
            // init 段可能被 AES 加密（IV 按 RFC 应显式给出，缺失时退化用
            // 首个媒体分片的序号）；解完不是 fMP4 再试按明文保留——部分源
            // 只加密分片、init 本身明文。
            if (!EnsureKey(st, map.key_uri)) {
                st->Fail(L"解密 key 获取失败（HLS AES-128）");
                return;
            }
            std::vector<std::uint8_t> key;
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                auto it = st->keys.find(map.key_uri);
                if (it != st->keys.end()) key = it->second;
            }
            const int first_seq = items.empty() ? 0 : items[0].index;
            const std::vector<std::uint8_t> iv =
                DeriveIv(map.iv, map.iv_explicit, first_seq);
            std::vector<std::uint8_t> plain = data;
            if (key.size() == 16 &&
                Aes128CbcDecrypt(key.data(), iv.data(), &plain) &&
                HasFmp4BoxSignature(plain)) {
                data = std::move(plain);
            } else if (HasFmp4BoxSignature(data)) {
                DBG("SETUP init 段实为明文（EXT-X-KEY 不适用），按明文使用\n");
            } else {
                st->Fail(L"init 段解密失败（HLS AES-128）");
                return;
            }
        }
        if (!HasFmp4BoxSignature(data)) {
            st->Fail(L"init 段（#EXT-X-MAP）不是 fMP4 格式");
            return;
        }
        st->init_data =
            std::make_shared<std::vector<std::uint8_t>>(std::move(data));
        st->init_size = st->init_data->size();
        DBG("SETUP init url=%s size=%llu\n", map.uri.c_str(),
            static_cast<unsigned long long>(st->init_size));
    }

    // ---- AES-128 key：每个不同 URI 取一次（分片与 init 共用缓存）----
    bool any_enc = !map.key_uri.empty();
    std::vector<std::string> key_uris;
    for (const auto& it : items) {
        if (it.key_uri.empty()) continue;
        any_enc = true;
        if (std::find(key_uris.begin(), key_uris.end(), it.key_uri) ==
            key_uris.end())
            key_uris.push_back(it.key_uri);
    }
    for (const auto& k : key_uris) {
        if (!EnsureKey(st, k)) {
            st->Fail(L"解密 key 获取失败（HLS AES-128）");
            return;
        }
    }
    st->any_encrypted.store(any_enc);
    DBG("SETUP segs=%zu media_seq=%llu live=%d fmp4=%d keys=%zu enc=%d\n",
        items.size(), static_cast<unsigned long long>(seq), (int)live,
        (int)map.present, key_uris.size(), (int)any_enc);

    st->list_ready.store(true);
    st->cv.notify_all();

    // 8 个下载线程：加快预取，让播放前沿之后尽快填满 60min 缓冲水位，
    // 网络抖动时也有充足备胎片。
    for (int i = 0; i < 8; ++i) st->workers.emplace_back(DownloadLoop, st);
    st->sched_th = std::thread(ScheduleLoop, st);
    // AES-128 内容解密后每段比原分片短 1..16 字节（去 PKCS7 填充）。若仍按加密
    // 分片大小做 Range 探测，ServeRange 的字节映射会与「实际外发的解密大小」错位、
    // 总长对不上 → 解码错误或死循环发空字节。AES 内容不走 Range 探测，改用
    // ServeChunked 顺序流式（按真实解密字节外发），从根本上消除大小不一致。
    if (!live && !any_enc) ProbeSizes(st);
    } catch (const std::exception& e) {
        ErrLog("EXC setup: %s\n", e.what());
        st->Fail(L"初始化异常（内存不足或播放列表异常）");
    } catch (...) {
        ErrLog("EXC setup: unknown\n");
        st->Fail(L"初始化异常");
    }
}

// ───────────────────────── 本地代理 ─────────────────────────

bool SendAll(SOCKET c, const char* p, int n) {
    while (n > 0) {
        const int k = send(c, p, n, 0);
        if (k <= 0) return false;
        p += k;
        n -= k;
    }
    return true;
}

bool SendHead(SOCKET c, const char* head) {
    return SendAll(c, head, static_cast<int>(strlen(head)));
}

// 等待列表就绪（最长 25s）。false = 超时/失败/停止。
bool WaitForList(const std::shared_ptr<HlsState>& st) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(25);
    std::unique_lock<std::mutex> lk(st->mtx);
    while (!st->list_ready.load() && !st->list_failed && !st->stop.load()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        st->cv.wait_for(lk, std::chrono::milliseconds(100));
    }
    return st->list_ready.load();
}

// 输出流的 Content-Type（MF 嗅探/选解封装器的依据）：fMP4 → mp4，否则 TS。
const char* StreamContentType(const HlsState& st) {
    return st.is_fmp4.load() ? "video/mp4" : "video/mp2t";
}

// 点播 range 模式：把 [a, b]（含端点）按字节边界映射写出。
// fMP4：init 段占据 [0, init_size)，其后才是各分片的前缀和。
bool ServeRange(std::shared_ptr<HlsState> st, SOCKET c, std::uint64_t a,
                std::uint64_t b) {
    const std::uint64_t total = st->total_size.load();
    if (total == 0 || a >= total) return false;
    if (b == UINT64_MAX || b >= total) b = total - 1;
    char head[320];
    std::snprintf(head, sizeof(head),
                  "HTTP/1.1 206 Partial Content\r\n"
                  "Content-Type: %s\r\n"
                  "Accept-Ranges: bytes\r\n"
                  "Content-Range: bytes %llu-%llu/%llu\r\n"
                  "Content-Length: %llu\r\n"
                  "Connection: close\r\n\r\n",
                  StreamContentType(*st),
                  static_cast<unsigned long long>(a),
                  static_cast<unsigned long long>(b),
                  static_cast<unsigned long long>(total),
                  static_cast<unsigned long long>(b - a + 1));
    if (!SendHead(c, head)) return false;

    // init 段在 list_ready 前已取好，这里只读快照
    const auto init = st->is_fmp4.load() ? st->init_data : nullptr;
    const std::uint64_t init_sz = init ? init->size() : 0;
    std::uint64_t pos = a;
    while (pos <= b && !st->stop.load()) {
        if (pos < init_sz) {   // 先发 init 段字节
            const std::uint64_t take =
                std::min<std::uint64_t>(b - pos + 1, init_sz - pos);
            if (!SendAll(c, reinterpret_cast<const char*>(init->data()) + pos,
                         static_cast<int>(take)))
                return false;
            pos += take;
            continue;
        }
        // 定位分片（前缀和，从 init 段之后起算）
        std::uint64_t prefix = init_sz;
        int seg_index = -1;
        std::shared_ptr<Segment> seg;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            for (auto& s : st->segs) {
                if (!s) continue;
                auto cached = s->size ? nullptr : CacheGet(s->index, st->epoch);
                const std::uint64_t sz =
                    s->size ? s->size : (cached ? cached->size() : 0);
                if (pos < prefix + sz) { seg_index = s->index; seg = s; break; }
                prefix += sz;
            }
        }
        if (!seg) return false;
        const std::uint64_t in_seg = pos - prefix;
        auto data = WaitSegReady(st, seg_index, 30000);
        if (!data || data->empty()) return false;
        const std::uint64_t take =
            std::min<std::uint64_t>(b - pos + 1, data->size() - in_seg);
        if (!SendAll(c, reinterpret_cast<const char*>(data->data()) + in_seg,
                     static_cast<int>(take)))
            return false;
        pos += take;
    }
    return pos > b;
}

// 直播/未知大小：chunked 顺序流（fMP4 先发 init 段，再按序发分片）。
// start_sec > 0：按 #EXTINF 累加定位到目标时间所在分片，从该分片起输出。
// 这是「拖动进度条」在无 Range / AES-128 流上唯一可行的实现：MF 对
// chunked 流 SetCurrentTime 完全无效，只能让宿主用带起点的 URL 重开会话。
bool ServeChunked(std::shared_ptr<HlsState> st, SOCKET c, double start_sec,
                  unsigned long long seek_gen = 0) {
    char head[192];
    std::snprintf(head, sizeof(head),
                  "HTTP/1.1 200 OK\r\n"
                  "Content-Type: %s\r\n"
                  "Transfer-Encoding: chunked\r\n"
                  "Connection: close\r\n\r\n",
                  StreamContentType(*st));
    if (!SendHead(c, head)) return false;
    if (st->is_fmp4.load()) {
        const auto init = st->init_data;
        if (!init || init->empty()) return false;
        char sz[32];
        std::snprintf(sz, sizeof(sz), "%zx\r\n", init->size());
        if (!SendHead(c, sz) ||
            !SendAll(c, reinterpret_cast<const char*>(init->data()),
                     static_cast<int>(init->size())) ||
            !SendHead(c, "\r\n"))
            return false;
    }
    // 起始序号 = 首片全局序号（MEDIA-SEQUENCE 可能不为 0）；
    // start_sec > 0 时按 #EXTINF 累加跳过前面的分片。
    int index = 0;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (!st->segs.empty() && st->segs.front()) index = st->segs.front()->index;
        if (start_sec > 0.0) {
            double acc = 0.0;
            for (const auto& s : st->segs) {
                if (!s) continue;
                if (acc + s->duration > start_sec) {
                    index = s->index;
                    break;
                }
                acc += s->duration;
            }
        } else {
            // 无起点连接（MF 重连/恢复播放）：从当前播放位置（或已服务前沿）
            // 续传，而不是回到第 0 片从头重播。
            int resume = st->play_index.load();
            if (resume < 0) resume = st->served_index.load();
            if (resume >= 0 && st->FindSegUnlocked(resume)) index = resume;
        }
    }
    // 只在「按起点跳转」的连接上调整 DownloadLoop 的下载前沿。
    // ★ 2026-11-28 修正：不能一律单调。
    //   · MF 重连：复用宿主给的 URL（含 tick）→ seek_gen 不变，前沿只进不退，
    //     防止 16:35 那种「600s 缓冲被小 start_sec 误报成 0」。
    //   · 宿主主动 seek（拖动 / 续播重开）：URL 里的 tick 每次都变 → 这是真跳转，
    //     前沿必须重置到新起点（包括向后跳）。旧代码把它也当重连，导致
    //     served_index 停在旧位置、AheadReadySeconds 永远为 0、进度锁死。
    if (start_sec > 0.0) {
        const unsigned long long old_gen = st->seek_gen.load();
        const bool host_seek = seek_gen != 0 && seek_gen != old_gen;
        int frontier = index;
        if (host_seek) {
            st->seek_gen.store(seek_gen);
            st->served_index.store(frontier);
            DBG("SEEK gen %llu -> %llu reset frontier to seg=%d start=%.2f\n",
                old_gen, seek_gen, frontier, start_sec);
        } else {
            const int old = st->served_index.load();
            frontier = std::max(old, index);   // MF 重连：只进不退
            st->served_index.store(frontier);
        }
        // 同步全局播放前沿（多会话取 min，避免误删别的会话要用的片）。
        for (;;) {
            int cur = g_play_frontier.load();   // CAS 需可写 expected
            const int next = cur < 0 ? frontier : std::min(cur, frontier);
            if (cur == next || g_play_frontier.compare_exchange_weak(cur, next))
                break;
        }
    }
    DBG("SERVE chunked start=%.2f first_seg=%d\n", start_sec, index);
    while (!st->stop.load()) {
        // ★ 2026-12-11：代理侧流控。MF 会以远高于播放的速度顺序预读本地
        //   chunked 流，若无限供应，served 会被推到片尾，随后缓存只能保留
        //   播放前方一小段 → 分片边界反复等待/自愈 → 有缓冲仍微卡。
        //   这里只允许读到「真实播放位置 + kPrefetchWindow」片；播放推进
        //   后自动放行。暂停时连接保持等待（Close 会置 stop 退出）。
        const int play_idx = st->play_index.load();
        if (!st->live.load() && play_idx >= 0 &&
            index > play_idx + kPrefetchWindow) {
            Sleep(100);
            continue;
        }
        auto seg = st->FindSeg(index);
        if (!seg) {
            if (st->live) {   // 等列表刷新出更多分片
                Sleep(250);
                continue;
            }
            break;   // 点播顺序到头
        }
        auto data = WaitSegReady(st, index, 30000);
        if (!data || data->empty()) {
            // 分片超时/失败：绝不能发 0\r\n\r\n 正常结束块——那会被 MF 当成
            // 完整文件结尾（假 EOF），表现为播到一半直接结束/进度锁死。
            // 直接断连，让 MF 识别为网络中断并重连/自愈。
            ErrLog("SERVE 断流 index=%d（分片未就绪，不发终止块）\n", index);
            return false;
        }
        char sz[32];
        std::snprintf(sz, sizeof(sz), "%zx\r\n", data->size());
        if (!SendHead(c, sz) ||
            !SendAll(c, reinterpret_cast<const char*>(data->data()),
                     static_cast<int>(data->size())) ||
            !SendHead(c, "\r\n"))
            return false;
        ++index;
    }
    return SendHead(c, "0\r\n\r\n");
}

void HandleConn(std::shared_ptr<HlsState> st, SOCKET c) {
    char req[8192];
    int total = 0;
    while (total < static_cast<int>(sizeof(req)) - 1) {
        const int k = recv(c, req + total,
                           static_cast<int>(sizeof(req)) - 1 - total, 0);
        if (k <= 0) { closesocket(c); return; }
        total += k;
        req[total] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }
    req[total] = '\0';
    char method[16] = {}, raw_path[512] = {};
    bool ok = false;
    if (sscanf(req, "%15s %511s", method, raw_path) == 2 &&
        _stricmp(method, "GET") == 0) {
        const char* range = strstr(req, "Range:");
        if (char* q = strchr(raw_path, '?')) *q = '\0';
        const std::string path(raw_path);
        const size_t n = path.size();
        // 允许带起点前缀：/s/<秒>/stream.ts（仍以 .ts 结尾，MF 才能按扩展名
        // 选对解封装器；用 ?start= 会让 MF 嗅探不到 .ts）。
        const bool req_ts = n >= 10 && path.compare(n - 10, 10, "/stream.ts") == 0;
        const bool req_mp4 = n >= 11 && path.compare(n - 11, 11, "/stream.mp4") == 0;
        double start_sec = 0.0;
        unsigned long long seek_gen = 0;
        std::string start_prefix;
        if (n > 3 && path.compare(0, 3, "/s/") == 0) {
            const size_t slash = path.find('/', 3);
            if (slash != std::string::npos && slash > 3) {
                start_sec = atof(path.substr(3, slash - 3).c_str());
                if (start_sec > 0.0) {
                    // 新格式 /s/<秒>/<tick>/stream.ts：tick 是宿主跳转代次。
                    // 旧格式 /s/<秒>/stream.ts 没有 tick → seek_gen=0（重连语义）。
                    const size_t gen_end = path.find('/', slash + 1);
                    if (gen_end != std::string::npos && gen_end > slash + 1) {
                        const std::string gen_str =
                            path.substr(slash + 1, gen_end - slash - 1);
                        bool digits = !gen_str.empty();
                        for (char ch : gen_str)
                            if (ch < '0' || ch > '9') { digits = false; break; }
                        if (digits)
                            seek_gen = std::strtoull(gen_str.c_str(),
                                                     nullptr, 10);
                        // fMP4 重定向必须保留整个 /s/<秒>/<tick> 前缀，
                        // 否则第二次请求丢掉代次，会被误判成 MF 重连。
                        start_prefix = path.substr(0, gen_end);
                    } else {
                        start_prefix = path.substr(0, slash);
                    }
                } else {
                    start_sec = 0.0;
                }
            }
        }
        if (req_ts || req_mp4) {
            if (!WaitForList(st)) {
                SendHead(c, "HTTP/1.1 503 Service Unavailable\r\n"
                            "Connection: close\r\n\r\n");
            } else if (req_ts && st->is_fmp4.load()) {
                // fMP4 内容改走 .mp4 路径：MF 按 URL 扩展名/重定向后的
                // 地址选解封装器，fMP4 字节若停在 .ts 上会被交给 TS 解析。
                // 重定向必须保留起点前缀，否则跳转信息在第二次请求里丢失。
                char loc[256];
                std::snprintf(loc, sizeof(loc),
                              "HTTP/1.1 302 Found\r\n"
                              "Location: http://127.0.0.1:%d%s/stream.mp4\r\n"
                              "Content-Length: 0\r\n"
                              "Connection: close\r\n\r\n",
                              st->port, start_prefix.c_str());
                ok = SendHead(c, loc);
                DBG("REDIRECT /stream.ts -> %s/stream.mp4 (fMP4 init=%llu)\n",
                    start_prefix.c_str(),
                    static_cast<unsigned long long>(st->init_size));
            } else if (start_sec > 0.0) {
                // 拖动进度条：从目标时间所在分片开始输出（含 fMP4 init 段）。
                // 带起点时一律 chunked：MF 对无 Content-Length 的流无法
                // SetCurrentTime，但重开会话后画面本身就从目标处开始。
                ok = ServeChunked(std::move(st), c, start_sec, seek_gen);
            } else if (st->sizes_ok.load()) {
                // 点播：Range: bytes=A-B | A- | -N(忽略后缀语义，按 A=0)
                std::uint64_t a = 0, b = UINT64_MAX;
                if (range) {
                    const char* p = strstr(range, "bytes=");
                    if (p) {
                        unsigned long long va = 0, vb = 0;
                        if (sscanf(p, "bytes=%llu-%llu", &va, &vb) >= 1) {
                            a = va;
                            b = vb ? vb : UINT64_MAX;
                        }
                    }
                }
                ok = ServeRange(std::move(st), c, a, b);
            } else {
                ok = ServeChunked(std::move(st), c, 0.0);
            }
        } else {
            SendHead(c, "HTTP/1.1 404 Not Found\r\nConnection: close\r\n\r\n");
        }
    }
    if (!ok) { /* 已尽力输出，失败静默 */ }
    shutdown(c, SD_SEND);
    closesocket(c);
}

// 每连接一个线程，但必须限流：MF 重建/拖动时会连开多条流，无限 detach
// 会在内存已经紧张时让 std::thread 构造抛 std::system_error（崩溃转储里
// _Throw_Cpp_error(6)，调用者是 AcceptLoop）。超限时直接拒绝新连接。
std::atomic<int> g_live_conns{0};
constexpr int kMaxLiveConns = 12;

void AcceptLoop(std::shared_ptr<HlsState> st) {
    while (!st->stop.load()) {
        SOCKET c = INVALID_SOCKET;
        bool counted = false;
        try {
            sockaddr_in peer{};
            int len = sizeof(peer);
            c = accept(st->listener,
                       reinterpret_cast<sockaddr*>(&peer), &len);
            if (c == INVALID_SOCKET) break;   // listener 已关（VPClose）
            if (g_live_conns.load() >= kMaxLiveConns) {
                ErrLog("ACCEPT 并发上限 %d，拒绝新连接\n", kMaxLiveConns);
                closesocket(c);
                c = INVALID_SOCKET;
                continue;
            }
            g_live_conns.fetch_add(1);
            counted = true;
            // 每个连接一个线程：异常必须在这里吞掉，否则逃出线程边界 →
            // std::terminate → 整个播放器闪退。★ 2026-12-08：连
            // std::thread 构造本身也放进 try —— 最新转储（TTPlayer.exe.
            // 18856.dmp）显示崩溃栈是 AcceptLoop → std::_Throw_Cpp_error(6)
            // → ucrtbase abort，正是内存耗尽时创建连接线程失败。
            std::thread([st, c]() {
                struct ConnGuard {
                    ~ConnGuard() { g_live_conns.fetch_sub(1); }
                } guard;
                try {
                    HandleConn(st, c);
                } catch (const std::exception& e) {
                    ErrLog("EXC conn: %s\n", e.what());
                    closesocket(c);
                } catch (...) {
                    ErrLog("EXC conn: unknown\n");
                    closesocket(c);
                }
            }).detach();
            counted = false;   // 连接计数已交给线程 guard
        } catch (const std::exception& e) {
            if (counted) g_live_conns.fetch_sub(1);
            if (c != INVALID_SOCKET) closesocket(c);
            ErrLog("EXC accept: %s\n", e.what());
            Sleep(100);
        } catch (...) {
            if (counted) g_live_conns.fetch_sub(1);
            if (c != INVALID_SOCKET) closesocket(c);
            ErrLog("EXC accept: unknown\n");
            Sleep(100);
        }
    }
}

std::wstring HlsProbe(const std::wstring& url) {
    std::wstring low = url;
    std::transform(low.begin(), low.end(), low.begin(), ::towlower);
    const size_t q = low.find(L'?');
    if (q != std::wstring::npos) low = low.substr(0, q);
    if (low.size() >= 5 && low.rfind(L".m3u8") == low.size() - 5) return url;
    if (low.find(L"m3u8") != std::wstring::npos) return url;
    return {};
}

int g_ws_ref = 0;

} // namespace

// ───────────────────────── 导出接口 ─────────────────────────
// 与音频插件 ttpGetSoundAddIn 同构的工厂模式：唯一导出 ttpGetVideoProtocol。

namespace {

int VpApiVersion() { return VP_PROTOCOL_API_VERSION; }

void VpInfo(VPProtocolInfo* out) {
    if (!out) return;
    try {
        out->name = L"HLS";
        out->vendor = L"TTPlayer built-in (m3u8 -> local stream proxy)";
        out->api_version = VP_PROTOCOL_API_VERSION;
    } catch (...) {
    }
}

int VpProbe(const wchar_t* url) {
    if (!url) return 0;
    try {
    std::wstring low = url;
    std::transform(low.begin(), low.end(), low.begin(), ::towlower);
    const size_t q = low.find(L'?');
    if (q != std::wstring::npos) low = low.substr(0, q);
    if (low.size() >= 5 && low.rfind(L".m3u8") == low.size() - 5) return 100;
    if (low.find(L"m3u8") != std::wstring::npos) return 90;
    return 0;
    } catch (...) {
        return 0;
    }
}

// ★ 2026-12-08 健壮性：宿主在轮询线程/UI 线程都会调 Poll*，而旧实现
//   VpClose 一进来就 delete 会话句柄，Poll* 可能正拿着同一个裸指针 →
//   偶发 use-after-free 闪退。用全局集合登记句柄：Close 先从集合摘除并
//   置 stop，轮询拿不到句柄就安全返回错误；已取到 shared_ptr 的轮询继续
//   用引用计数保活，Close 等线程退出后才 delete 句柄。
std::mutex g_sessions_mtx;
std::unordered_set<std::shared_ptr<HlsState>*> g_live_sessions;

std::shared_ptr<HlsState> GetSession(VPSession* s) {
    if (!s) return {};
    std::lock_guard<std::mutex> lk(g_sessions_mtx);
    auto* holder = reinterpret_cast<std::shared_ptr<HlsState>*>(s);
    if (!g_live_sessions.count(holder)) return {};
    return *holder;
}

// 线程 join 也可能抛 system_error；异常绝不能从插件导出函数逃出去。
void JoinNoThrow(std::thread& t) {
    if (!t.joinable()) return;
    try { t.join(); } catch (...) {}
}

void ShutdownState(const std::shared_ptr<HlsState>& st) {
    if (!st) return;
    st->stop.store(true);
    if (st->listener != INVALID_SOCKET) {
        closesocket(st->listener);   // 唤醒阻塞中的 accept()
        st->listener = INVALID_SOCKET;
    }
    st->cv.notify_all();
    JoinNoThrow(st->setup_th);
    JoinNoThrow(st->sched_th);
    for (auto& t : st->workers) JoinNoThrow(t);
    JoinNoThrow(st->accept_th);
}

VPSession* VpOpen(const wchar_t* url, const VPHttpConfig* cfg,
                  wchar_t* out_media_url, int cch_media_url) {
    if (!url || !out_media_url || cch_media_url <= 0) return nullptr;
    std::shared_ptr<HlsState> st;
    bool ws_inited = false;
    try {
        if (HlsProbe(url).empty()) return nullptr;

        if (g_ws_ref == 0) {
            WSADATA wsa{};
            if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return nullptr;
        }
        g_ws_ref++;
        ws_inited = true;
        CacheReset();

        st = std::make_shared<HlsState>();
        st->epoch = g_cache_epoch.load();   // CacheReset 已递增，绑定本会话代次
        st->origin = url;
        st->user_agent = cfg && cfg->user_agent ? cfg->user_agent : L"";
        st->referer = cfg && cfg->referer ? cfg->referer : L"";
        st->timeout_ms = cfg && cfg->timeout_ms > 0 ? cfg->timeout_ms : 8000;
        // options JSON：{"headers":{"Referer":"...","Origin":"...","Cookie":"..."}}
        // 或 {"referer":"...","user_agent":"..."}。统一写入 extra_headers，
        // 后续所有 HTTP（m3u8/key/ts）都会携带，解决 403/防盗链。
        if (cfg && cfg->options && *cfg->options) {
            try {
                const std::string js = WideToAscii(cfg->options);
                auto j = nlohmann::json::parse(js, nullptr, false);
                if (!j.is_discarded() && j.is_object()) {
                    auto put = [&](const std::string& k, const std::string& v) {
                        if (k.empty() || v.empty()) return;
                        const std::wstring wk = AsciiToWide(k);
                        const std::wstring wv = AsciiToWide(v);
                        if (_wcsicmp(wk.c_str(), L"Referer") == 0) {
                            if (st->referer.empty()) st->referer = wv;
                        } else if (_wcsicmp(wk.c_str(), L"User-Agent") == 0) {
                            if (st->user_agent.empty()) st->user_agent = wv;
                        } else {
                            st->extra_headers[wk] = wv;
                        }
                    };
                    if (j.contains("referer") && j["referer"].is_string())
                        put("Referer", j["referer"].get<std::string>());
                    if (j.contains("user_agent") && j["user_agent"].is_string())
                        put("User-Agent", j["user_agent"].get<std::string>());
                    if (j.contains("headers") && j["headers"].is_object()) {
                        for (auto it = j["headers"].begin();
                             it != j["headers"].end(); ++it) {
                            if (it.value().is_string())
                                put(it.key(), it.value().get<std::string>());
                        }
                    }
                }
            } catch (...) {
            }
        }

        // 本地监听 socket（随机端口）
        st->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (st->listener == INVALID_SOCKET) {
            g_ws_ref--;
            return nullptr;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(st->listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(st->listener, 8) != 0) {
            closesocket(st->listener);
            st->listener = INVALID_SOCKET;
            g_ws_ref--;
            return nullptr;
        }
        sockaddr_in bound{};
        int blen = sizeof(bound);
        getsockname(st->listener, reinterpret_cast<sockaddr*>(&bound), &blen);
        st->port = ntohs(bound.sin_port);

        swprintf(out_media_url, static_cast<size_t>(cch_media_url),
                 L"http://127.0.0.1:%d/stream.ts", st->port);

        st->setup_th = std::thread(SetupThread, st);
        st->accept_th = std::thread(AcceptLoop, st);

        // 裸指针出接口；VPClose 时统一回收。先登记再返回，避免窗口期。
        auto* holder = new std::shared_ptr<HlsState>(st);
        {
            std::lock_guard<std::mutex> lk(g_sessions_mtx);
            g_live_sessions.insert(holder);
        }
        return reinterpret_cast<VPSession*>(holder);
    } catch (const std::exception& e) {
        ErrLog("EXC open: %s\n", e.what());
    } catch (...) {
        ErrLog("EXC open: unknown\n");
    }
    if (st) {
        ShutdownState(st);
        st.reset();
    }
    if (ws_inited && g_ws_ref > 0) g_ws_ref--;
    return nullptr;
}

int VpPoll(VPSession* s, wchar_t* out_err, int cch_err) {
    try {
    auto st = GetSession(s);
    if (!st) return VP_POLL_ERROR;
    if (st->stop.load() || st->list_failed) {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (out_err && cch_err > 0) {
            wcsncpy(out_err, st->error.empty() ? L"HLS 会话已停止" : st->error.c_str(),
                    static_cast<size_t>(cch_err - 1));
            out_err[cch_err - 1] = L'\0';
        }
        return VP_POLL_ERROR;
    }
    if (!st->list_ready.load()) return VP_POLL_CONNECTING;
    // 首片就绪（或长度探测完成）即认为可开播。首片取位置 0 —— 全局序号
    // （MEDIA-SEQUENCE）未必从 0 开始，不能拿 FindSeg(0) 判断。
    std::shared_ptr<Segment> first;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (!st->segs.empty()) first = st->segs.front();
    }
    if ((first && first->state.load() == 2) || st->sizes_probed.load())
        return VP_POLL_READY;
    return VP_POLL_CONNECTING;
    } catch (const std::exception& e) {
        ErrLog("EXC poll: %s\n", e.what());
        return VP_POLL_ERROR;
    } catch (...) {
        ErrLog("EXC poll: unknown\n");
        return VP_POLL_ERROR;
    }
}

// 媒体秒 → 分片序号：累加 #EXTINF 时长，定位 pos 所在片。
// 调用方需持 st->mtx。找不到返回 -1。
int IndexForMediaTime(const std::shared_ptr<HlsState>& st, double pos_sec) {
    if (pos_sec < 0.0) return -1;
    double acc = 0.0;
    for (const auto& s : st->segs) {
        if (!s) continue;
        const double d = s->duration > 0.0 ? s->duration : 6.0;
        if (acc + d > pos_sec) return s->index;
        acc += d;
    }
    return -1;
}

// 播放前沿起连续就绪的秒数（state=2 且缓存命中；缓存逐出即断点）。
double AheadReadySeconds(const std::shared_ptr<HlsState>& st, double cap) {
    // ★ 2026-12-09：缓冲百分比/秒数必须从「真实播放位置」起算。旧实现用
    //   served_index（网络预读前沿），MF 预读到片尾后从片尾往后数=0 →
    //   pct=0 → 宿主数据闸门冻结进度、反复重建。宿主已上报时用 play_pos。
    const int reported = st->play_index.load();
    const int served = reported >= 0 ? reported : st->served_index.load();
    double ready_sec = 0.0;
    std::lock_guard<std::mutex> lk(st->mtx);
    for (const auto& seg : st->segs) {
        if (!seg || seg->index < served) continue;
        if (seg->state.load() != 2) break;          // 前沿断点：后续未下
        if (!CacheGet(seg->index, st->epoch)) break;  // 已逐出（自愈重下中）
        ready_sec += seg->duration > 0.0 ? seg->duration : 6.0;
        // ★ 2026-12-02 钳平 cap：旧实现超过 cap 就 break 但把「跨过 cap 的
        //   那一片」整片计入（599+5=604），随着前沿逐片前进，累加值在
        //   600~604 之间来回跳，缓冲条末端跟着前后抖。钳到 cap 后恒定 600。
        if (ready_sec >= cap) {
            ready_sec = cap;
            break;
        }
    }
    return ready_sec;
}

// 缓冲进度 0-100：播放前沿（served_index）起**连续就绪**的分片时长占
// 15 秒目标缓冲的比例。宿主用它把「正在缓冲」提示升级为「正在缓冲 n%」。
// 未就绪 / 列表未就绪返回 0（正在缓冲且前方无数据），会话不可用返回 -1。
int VpPollBuffering(VPSession* s) {
    try {
        auto st = GetSession(s);
        if (!st) return -1;
        if (st->stop.load() || st->list_failed || !st->list_ready.load())
            return -1;
        constexpr double kTargetSeconds = 15.0;
        const double ready_sec = AheadReadySeconds(st, kTargetSeconds);
        if (ready_sec <= 0.0) return 0;
        const double ratio = ready_sec / kTargetSeconds * 100.0;
        return ratio >= 100.0 ? 100 : static_cast<int>(ratio);
    } catch (const std::exception& e) {
        ErrLog("EXC poll_buffering: %s\n", e.what());
        return -1;
    } catch (...) {
        return -1;
    }
}

// 当前正在服务的分片在媒体时间轴上的起始秒（点播）。宿主用它校正 seek 后
// MF 回退到关键帧造成的进度偏差（用户拖到 1418s、MF 从 1406s 关键帧解码）。
// 直播 / 列表未就绪 / 未知返回 -1。
double VpPollServedPos(VPSession* s) {
    try {
        auto st = GetSession(s);
        if (!st) return -1.0;
        if (st->stop.load() || st->list_failed || !st->list_ready.load())
            return -1.0;
        if (st->live.load()) return -1.0;
        const int served = st->served_index.load();
        if (served < 0) return -1.0;
        double acc = 0.0;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            for (const auto& seg : st->segs) {
                if (!seg) continue;
                if (seg->index >= served) break;
                acc += seg->duration > 0.0 ? seg->duration : 6.0;
            }
        }
        return acc;
    } catch (const std::exception& e) {
        ErrLog("EXC poll_served: %s\n", e.what());
        return -1.0;
    } catch (...) {
        return -1.0;
    }
}

// 前方连续就绪秒数（cap 600）：进度条浅色缓冲段用——15s 百分比目标在
// 长片上只有几像素，看不出预加载进度（用户反馈）。匹配 60min 持续缓冲水位。
int VpPollBuffered(VPSession* s) {
    try {
        auto st = GetSession(s);
        if (!st) return -1;
        if (st->stop.load() || st->list_failed || !st->list_ready.load())
            return -1;
        const double ready_sec = AheadReadySeconds(st, 600.0);
        return static_cast<int>(ready_sec);
    } catch (const std::exception& e) {
        ErrLog("EXC poll_buffered: %s\n", e.what());
        return -1;
    } catch (...) {
        return -1;
    }
}

// 宿主上报真实显示位置（秒）。插件把「播放前沿」与「网络预读前沿」分离：
// 缓存逐出保护线、缓冲百分比都改用这里换算的 play_index，不再被 MF 的
// 激进预读（served 冲到片尾）带偏。异常吞掉，绝不影响宿主 UI 线程。
void VpReportPlayPos(VPSession* s, double pos_sec) {
    try {
        auto st = GetSession(s);
        if (!st || pos_sec < 0.0) return;
        st->play_pos_sec.store(pos_sec);
        int idx = -1;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            idx = IndexForMediaTime(st, pos_sec);
        }
        if (idx >= 0) {
            st->play_index.store(idx);
            // 只更新当前 epoch 的会话，避免旧会话残留线程污染新缓存。
            if (st->epoch == g_cache_epoch.load())
                g_play_protect_index.store(idx);
        }
    } catch (const std::exception& e) {
        ErrLog("EXC report_play_pos: %s\n", e.what());
    } catch (...) {}
}

void VpClose(VPSession* s) {
    if (!s) return;
    auto* holder = reinterpret_cast<std::shared_ptr<HlsState>*>(s);
    std::shared_ptr<HlsState> st;
    {
        // 先从集合摘除：此后 Poll* 不再能把裸指针转成 shared_ptr，
        // 已经取到引用的轮询由 shared_ptr 保活，不会 use-after-free。
        std::lock_guard<std::mutex> lk(g_sessions_mtx);
        auto it = g_live_sessions.find(holder);
        if (it == g_live_sessions.end()) return;   // 重复 Close / 已关闭
        st = *holder;
        g_live_sessions.erase(it);
    }
    bool ws_inited = g_ws_ref > 0;
    try {
        ShutdownState(st);
    } catch (const std::exception& e) {
        ErrLog("EXC close: %s\n", e.what());
    } catch (...) {
        ErrLog("EXC close: unknown\n");
    }
    // 连接线程持 shared_ptr 自灭；最后一份引用释放即析构。
    delete holder;
    st.reset();
    if (ws_inited) {
        int left = --g_ws_ref;
        if (left <= 0) {
            g_ws_ref = 0;
            WSACleanup();
        }
    }
}

} // namespace

// 唯一导出：工厂函数（对齐音频插件 ttpGetSoundAddIn）。
extern "C" __declspec(dllexport)
HRESULT WINAPI ttpGetVideoProtocol(VPProtocolApi* out) {
    if (!out) return E_POINTER;
    try {
        out->api_version = VpApiVersion;
        out->info = VpInfo;
        out->probe = VpProbe;
        out->open = VpOpen;
        out->poll = VpPoll;
        out->close = VpClose;
        out->poll_buffering = VpPollBuffering;
        out->poll_buffered = VpPollBuffered;
        out->poll_served_pos = VpPollServedPos;
        out->report_play_pos = VpReportPlayPos;
        return S_OK;
    } catch (...) {
        return E_FAIL;
    }
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) g_this_module = h;   // 供日志定位插件目录
    return TRUE;
}
