#include "ttplayer/video/video_history.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

#include <windows.h>

#include "ttplayer/core/text.h"
#include "ttplayer/video/video_cms.h"
#include "ttplayer/video/video_resolve.h"
#include "ttplayer/video/video_source_manager.h"

namespace ttplayer::video {

namespace {

using json = nlohmann::json;

std::mutex g_mutex;

std::filesystem::path RuntimeDir() {
    static std::filesystem::path cached;
    static std::once_flag once;
    std::call_once(once, [] {
        std::wstring exe_w(32768, L'\0');
        const DWORD n = GetModuleFileNameW(nullptr, exe_w.data(),
                                           static_cast<DWORD>(exe_w.size()));
        if (n == 0 || n >= exe_w.size()) return;
        exe_w.resize(n);
        std::error_code ec;
        cached = std::filesystem::path(exe_w).parent_path() / L"video";
        std::filesystem::create_directories(cached, ec);
    });
    return cached;
}

std::filesystem::path HistoryPath() { return RuntimeDir() / L"history.json"; }

std::string NowStamp() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_s(&local, &now);
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%m-%d %H:%M:%S", &local);
    return buf;
}

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    return core::WideToUtf8(w);
}

std::wstring ToWide(const std::string& s) {
    if (s.empty()) return {};
    return core::Utf8ToWide(s);
}

json EpisodeToJson(const VideoPlayerEpisode& ep) {
    json e;
    e["title"] = ToUtf8(ep.title);
    e["url"] = ToUtf8(ep.url);
    e["line"] = ToUtf8(ep.line);
    json arr = json::array();
    for (const auto& s : ep.sources)
        arr.push_back(json{{"url", ToUtf8(s.url)}, {"name", ToUtf8(s.name)}});
    if (!arr.empty()) e["sources"] = std::move(arr);
    return e;
}

VideoPlayerEpisode EpisodeFromJson(const json& e) {
    VideoPlayerEpisode ep;
    if (!e.is_object()) return ep;
    if (e.contains("title") && e["title"].is_string())
        ep.title = ToWide(e["title"].get<std::string>());
    if (e.contains("url") && e["url"].is_string())
        ep.url = ToWide(e["url"].get<std::string>());
    if (e.contains("line") && e["line"].is_string())
        ep.line = ToWide(e["line"].get<std::string>());
    if (e.contains("sources") && e["sources"].is_array()) {
        for (const auto& s : e["sources"]) {
            if (!s.is_object() || !s.contains("url") || !s["url"].is_string())
                continue;
            VideoPlayerSource src;
            src.url = ToWide(s["url"].get<std::string>());
            if (src.url.empty()) continue;
            if (s.contains("name") && s["name"].is_string())
                src.name = ToWide(s["name"].get<std::string>());
            ep.sources.push_back(std::move(src));
        }
    }
    return ep;
}

json EntryToJson(const VideoHistoryEntry& entry) {
    json j;
    j["id"] = ToUtf8(entry.id);
    j["title"] = ToUtf8(entry.title);
    j["site"] = ToUtf8(entry.site);
    j["detail"] = ToUtf8(entry.detail_id);
    j["cover"] = ToUtf8(entry.cover);
    j["line"] = ToUtf8(entry.line);
    j["current"] = entry.current_index;
    j["position"] = entry.position_ms;
    j["duration"] = entry.duration_ms;
    j["updated"] = entry.updated_at;
    json eps = json::array();
    for (const auto& ep : entry.episodes) eps.push_back(EpisodeToJson(ep));
    if (!eps.empty()) j["episodes"] = std::move(eps);
    return j;
}

VideoHistoryEntry EntryFromJson(const json& j) {
    VideoHistoryEntry entry;
    if (!j.is_object()) return entry;
    auto str = [&j](const char* key) -> std::wstring {
        if (!j.contains(key) || !j[key].is_string()) return {};
        return ToWide(j[key].get<std::string>());
    };
    entry.id = str("id");
    entry.title = str("title");
    entry.site = str("site");
    entry.detail_id = str("detail");
    entry.cover = str("cover");
    entry.line = str("line");
    if (j.contains("current") && j["current"].is_number_integer())
        entry.current_index = j["current"].get<int>();
    if (j.contains("position") && j["position"].is_number_integer())
        entry.position_ms = j["position"].get<int>();
    if (j.contains("duration") && j["duration"].is_number_integer())
        entry.duration_ms = j["duration"].get<int>();
    if (j.contains("updated") && j["updated"].is_number_integer())
        entry.updated_at = j["updated"].get<long long>();
    if (j.contains("episodes") && j["episodes"].is_array()) {
        for (const auto& e : j["episodes"]) {
            auto ep = EpisodeFromJson(e);
            if (!ep.url.empty()) entry.episodes.push_back(std::move(ep));
        }
    }
    return entry;
}

// 标题归一：用于「同一部片只保留一条历史」。跨源回退 / 不同站点会把同一部剧
// 记成两条（例如「现在就出发 第四季」和「现在就出发第4季」），列表里就是两个
// 几乎一样的条目。这里忽略空白与分隔符，并把中文数字换成阿拉伯数字，让
// 「第四季 / 第4季」归一到同一个键；集数不同（第1季 vs 第2季）仍然区分。
std::wstring TitleKey(const std::wstring& title) {
    std::wstring out;
    out.reserve(title.size());
    static const wchar_t kCnDigits[] = L"零一二三四五六七八九";
    for (wchar_t ch : title) {
        if (iswspace(ch)) continue;
        switch (ch) {
            case L'-': case L'_': case L'|': case L'｜': case L'·':
            case L'[': case L']': case L'【': case L'】':
            case L'(': case L')': case L'（': case L'）':
            case L'《': case L'》': case L'"': case L'\'':
                continue;
            default:
                break;
        }
        const wchar_t* digit = wcschr(kCnDigits, ch);
        if (digit) {
            out.push_back(static_cast<wchar_t>(L'0' + (digit - kCnDigits)));
            continue;
        }
        out.push_back(static_cast<wchar_t>(towlower(ch)));
    }
    return out;
}

// 同标题只留最近观看的一条（updated_at 大的优先）。调用方持锁。
void DedupeByTitle(std::vector<VideoHistoryEntry>* entries) {
    if (!entries) return;
    std::vector<VideoHistoryEntry> unique;
    unique.reserve(entries->size());
    for (auto& entry : *entries) {
        const std::wstring key = TitleKey(entry.title);
        if (key.empty()) {
            unique.push_back(std::move(entry));
            continue;
        }
        auto found = std::find_if(unique.begin(), unique.end(),
                                  [&key](const VideoHistoryEntry& e) {
                                      return TitleKey(e.title) == key;
                                  });
        if (found == unique.end()) {
            unique.push_back(std::move(entry));
        } else if (entry.updated_at > found->updated_at) {
            *found = std::move(entry);
        }
    }
    *entries = std::move(unique);
}

// 调用方必须持锁。
std::vector<VideoHistoryEntry> LoadLocked() {
    std::vector<VideoHistoryEntry> out;
    try {
        std::ifstream in(HistoryPath(), std::ios::binary);
        if (!in) return out;
        json root;
        in >> root;
        if (!root.is_object() || !root.contains("items") ||
            !root["items"].is_array())
            return out;
        for (const auto& item : root["items"]) {
            auto entry = EntryFromJson(item);
            if (!entry.id.empty()) out.push_back(std::move(entry));
        }
    } catch (...) {
        // 文件损坏：当作空历史，下一次写入会重建。
    }
    // 已经存在的跨源重复条目也在这里折叠成一条（下次写盘时一并清理）。
    DedupeByTitle(&out);
    return out;
}

// 调用方必须持锁。
bool SaveLocked(const std::vector<VideoHistoryEntry>& entries) {
    try {
        json root;
        root["version"] = 1;
        json items = json::array();
        for (const auto& e : entries) items.push_back(EntryToJson(e));
        root["items"] = std::move(items);
        const auto path = HistoryPath();
        if (path.empty()) return false;
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        auto tmp = path;
        tmp += L".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) return false;
            out << root.dump();
            out.flush();
            if (!out) return false;
        }
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            std::filesystem::remove(path, ec);
            std::filesystem::rename(tmp, path, ec);
        }
        return !ec;
    } catch (...) {
        return false;
    }
}

}  // namespace

void VideoHistoryLog(const std::string& message) {
    try {
        std::lock_guard<std::mutex> lk(g_mutex);
        const auto dir = RuntimeDir();
        if (dir.empty()) return;
        std::ofstream out(dir / L"history.log",
                          std::ios::binary | std::ios::app);
        if (!out) return;
        out << "[" << NowStamp() << "] " << message << "\r\n";
    } catch (...) {
    }
}

std::wstring MakeVideoHistoryId(const std::wstring& site,
                                const std::wstring& key) {
    if (site.empty() && key.empty()) return L"video";
    return site + L"|" + key;
}

std::vector<VideoHistoryEntry> LoadVideoHistory() {
    std::lock_guard<std::mutex> lk(g_mutex);
    auto entries = LoadLocked();
    std::stable_sort(entries.begin(), entries.end(),
                     [](const VideoHistoryEntry& a, const VideoHistoryEntry& b) {
                         return a.updated_at > b.updated_at;
                     });
    return entries;
}

bool UpsertVideoHistory(VideoHistoryEntry entry) {
    if (entry.id.empty()) return false;
    entry.updated_at = static_cast<long long>(std::time(nullptr));
    try {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto entries = LoadLocked();
        auto it = std::find_if(entries.begin(), entries.end(),
                               [&entry](const VideoHistoryEntry& e) {
                                   return e.id == entry.id;
                               });
        if (it != entries.end())
            *it = std::move(entry);
        else
            entries.insert(entries.begin(), std::move(entry));
        // 只保留最近 100 条，避免 history.json 无限膨胀。
        if (entries.size() > 100) entries.resize(100);
        DedupeByTitle(&entries);
        const bool ok = SaveLocked(entries);
        VideoHistoryLog(std::string("UPSERT ok=") + (ok ? "1" : "0") +
                        " id=" + ToUtf8(entry.id) +
                        " episodes=" + std::to_string(entry.episodes.size()) +
                        " cur=" + std::to_string(entry.current_index));
        return ok;
    } catch (...) {
        return false;
    }
}

bool UpdateVideoHistoryProgress(const std::wstring& id, int current_index,
                                int position_ms, int duration_ms) {
    if (id.empty()) return false;
    try {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto entries = LoadLocked();
        auto it = std::find_if(entries.begin(), entries.end(),
                               [&id](const VideoHistoryEntry& e) {
                                   return e.id == id;
                               });
        if (it == entries.end()) {
            VideoHistoryLog("PROGRESS miss id=" + ToUtf8(id));
            return false;
        }
        it->current_index = current_index;
        it->position_ms = position_ms;
        it->duration_ms = duration_ms;
        it->updated_at = static_cast<long long>(std::time(nullptr));
        const bool ok = SaveLocked(entries);
        VideoHistoryLog(std::string("PROGRESS ok=") + (ok ? "1" : "0") +
                        " id=" + ToUtf8(id) +
                        " cur=" + std::to_string(current_index) +
                        " pos=" + std::to_string(position_ms) +
                        " dur=" + std::to_string(duration_ms));
        return ok;
    } catch (...) {
        return false;
    }
}

bool RemoveVideoHistory(const std::wstring& id) {
    if (id.empty()) return false;
    try {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto entries = LoadLocked();
        // 同标题的隐藏重复条目一并删掉：否则删掉「最近的这一条」之后，
        // 归一后同名的旧记录会重新冒出来（看起来还是删不掉）。
        std::wstring title_key;
        for (const auto& entry : entries) {
            if (entry.id == id) {
                title_key = TitleKey(entry.title);
                break;
            }
        }
        const auto before = entries.size();
        entries.erase(std::remove_if(entries.begin(), entries.end(),
                                     [&id, &title_key](const VideoHistoryEntry& e) {
                                         if (e.id == id) return true;
                                         return !title_key.empty() &&
                                                TitleKey(e.title) == title_key;
                                     }),
                      entries.end());
        const bool removed = entries.size() != before;
        const bool ok = removed ? SaveLocked(entries) : true;
        VideoHistoryLog(std::string("REMOVE id=") + ToUtf8(id) +
                        " removed=" + (removed ? "1" : "0") +
                        " ok=" + (ok ? "1" : "0"));
        return removed && ok;
    } catch (...) {
        return false;
    }
}

bool FindVideoHistory(const std::wstring& id, VideoHistoryEntry* out) {
    if (id.empty() || !out) return false;
    try {
        std::lock_guard<std::mutex> lk(g_mutex);
        auto entries = LoadLocked();
        auto it = std::find_if(entries.begin(), entries.end(),
                               [&id](const VideoHistoryEntry& e) {
                                   return e.id == id;
                               });
        if (it == entries.end()) return false;
        *out = *it;
        return true;
    } catch (...) {
        return false;
    }
}

// ───────────────────────── 从历史打开（含重新解析） ─────────────────────────

namespace {

// 豆瓣资料页（豆瓣片单源给的 sharing_url / subject 页）：不是播放页。
// 历史里如果存的是这种地址，重新解析后仍要拦住，不能打开一个只能显示
// 「已跳过」的播放窗。
bool IsDoubanReferenceUrl(const std::wstring& url) {
    if (url.empty()) return false;
    const std::string u = ToUtf8(url);
    if (IsDirectMediaUrl(u)) return false;
    std::string lower;
    lower.reserve(u.size());
    for (unsigned char c : u) lower.push_back(static_cast<char>(tolower(c)));
    return lower.find("douban.com") != std::string::npos ||
           lower.find("doubanapp.com") != std::string::npos;
}

bool IsUnplayableHistoryUrl(const std::wstring& url) {
    if (url.empty()) return true;
    if (IsDoubanReferenceUrl(url)) return true;
    return IsCloudShareUrl(ToUtf8(url));
}

bool LineHasPlayableEpisode(const VideoLine& line) {
    for (const auto& ep : line.episodes) {
        if (!IsUnplayableHistoryUrl(ToWide(ep.url))) return true;
    }
    return false;
}

void FilterPlayableLines(VideoDetail* detail) {
    if (!detail) return;
    detail->lines.erase(
        std::remove_if(detail->lines.begin(), detail->lines.end(),
                       [](const VideoLine& line) {
                           return !LineHasPlayableEpisode(line);
                       }),
        detail->lines.end());
}

std::string NormalizeTitleForMatch(std::string s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        out.push_back(static_cast<char>(tolower(c)));
    }
    return out;
}

// 与 bridge_cmds_video.cpp 的 BuildPlayerEpisodes 同口径：以 pick_line 为基准
// 取集名/地址，并按相同下标汇总其它线路的地址（保证换集后仍可切换源）。
std::vector<VideoPlayerEpisode> BuildEpisodesForLine(
    const VideoDetail& detail, const VideoSite& site, int pick_line) {
    std::vector<VideoPlayerEpisode> out;
    if (pick_line < 0 ||
        static_cast<std::size_t>(pick_line) >= detail.lines.size())
        return out;
    auto abs_url = [&site](std::string u) {
        if (!site.play_url.empty() && u.find("://") == std::string::npos)
            u = site.play_url + u;
        return u;
    };
    const auto& base = detail.lines[static_cast<std::size_t>(pick_line)];
    const std::size_t count = std::min<std::size_t>(base.episodes.size(), 400);
    for (std::size_t ei = 0; ei < count; ++ei) {
        VideoPlayerEpisode ep;
        ep.title = ToWide(base.episodes[ei].name);
        ep.line = ToWide(base.name);
        ep.url = ToWide(abs_url(base.episodes[ei].url));
        if (ep.url.empty()) continue;
        for (const auto& ln : detail.lines) {
            if (ei >= ln.episodes.size()) continue;
            const std::string u = abs_url(ln.episodes[ei].url);
            if (u.empty()) continue;
            VideoPlayerSource s;
            s.url = ToWide(u);
            s.name = ToWide(ln.name);
            ep.sources.push_back(std::move(s));
        }
        out.push_back(std::move(ep));
    }
    return out;
}

// 只替换某条历史的选集/线路/封面，保留当前集、进度与 updated_at。
// 重新 LoadLocked + SaveLocked：刷新期间用户可能正在播放并写入进度，
// 不能拿启动时读到的旧快照整体覆盖。
bool ApplyRefreshedEpisodes(const std::wstring& id,
                            std::vector<VideoPlayerEpisode> episodes,
                            const std::wstring& line,
                            const std::wstring& cover,
                            const std::wstring& old_url,
                            const std::wstring& old_title,
                            const std::wstring& new_site = {},
                            const std::wstring& new_detail = {}) {
    if (id.empty() || episodes.empty()) return false;
    bool ok = false;
    std::size_t ep_count = 0;
    int current = 0;
    try {
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            auto entries = LoadLocked();
            auto it = std::find_if(entries.begin(), entries.end(),
                                   [&id](const VideoHistoryEntry& e) {
                                       return e.id == id;
                                   });
            if (it == entries.end()) return false;

            int mapped = -1;
            if (!old_url.empty()) {
                for (std::size_t i = 0; i < episodes.size(); ++i) {
                    if (episodes[i].url == old_url) {
                        mapped = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (mapped < 0 && !old_title.empty()) {
                for (std::size_t i = 0; i < episodes.size(); ++i) {
                    if (episodes[i].title == old_title) {
                        mapped = static_cast<int>(i);
                        break;
                    }
                }
            }
            // 集数映射变化：旧集在新列表里找不到（按 url / 集名都定位不到）或
            // 映射到了不同下标 → 旧进度属于别的集，必须清零，否则续播会跳错位置。
            const bool mapped_by_key = mapped >= 0;
            if (mapped < 0) {
                mapped = std::clamp(it->current_index, 0,
                                    static_cast<int>(episodes.size()) - 1);
            }
            const bool mapping_changed =
                !mapped_by_key || mapped != it->current_index;
            it->episodes = std::move(episodes);
            it->current_index = mapped;
            if (mapping_changed) {
                it->position_ms = 0;
                it->duration_ms = 0;
            }
            if (!line.empty()) it->line = line;
            if (!cover.empty()) it->cover = cover;
            // 跨源回退找到真正可播的源时，把 site/detail 一并改成实际源，
            // 否则下次刷新/打开仍会拿豆瓣片单源去解析并失败。
            if (!new_site.empty()) it->site = new_site;
            if (!new_detail.empty()) it->detail_id = new_detail;
            ep_count = it->episodes.size();
            current = it->current_index;
            ok = SaveLocked(entries);
        }
    } catch (...) {
        return false;
    }
    // 日志在锁外写：VideoHistoryLog 内部也锁 g_mutex（Windows 临界区虽可重入，
    // 但不依赖这个实现细节）。
    VideoHistoryLog(std::string("REFRESH apply ok=") + (ok ? "1" : "0") +
                    " id=" + ToUtf8(id) +
                    " eps=" + std::to_string(ep_count) +
                    " cur=" + std::to_string(current));
    return ok;
}

}  // namespace

int RefreshVideoHistoryFromSites(HWND notify) {
    static std::atomic<bool> refreshing{false};
    bool expected = false;
    if (!refreshing.compare_exchange_strong(expected, true)) return 0;
    struct ResetFlag {
        std::atomic<bool>& flag;
        ~ResetFlag() { flag.store(false); }
    } reset{refreshing};

    std::vector<VideoHistoryEntry> entries;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        entries = LoadLocked();
    }
    if (entries.empty()) return 0;

    VideoSourceManager mgr(RuntimeDir());
    musicfree::NetworkConfig net;
    net.user_agent =
        L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        L"(KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36";
    mgr.SetNetworkConfig(std::move(net));
    mgr.LoadCached();
    const auto sites = mgr.AllSites();

    int scanned = 0;
    int updated = 0;
    for (const auto& entry : entries) {
        if (entry.site.empty() || entry.detail_id.empty()) continue;
        ++scanned;
        const VideoSite* site = nullptr;
        for (const auto& s : sites) {
            if (ToWide(s.key) == entry.site || ToWide(s.name) == entry.site) {
                site = &s;
                break;
            }
        }
        if (!site) {
            VideoHistoryLog("REFRESH site-miss id=" + ToUtf8(entry.id) +
                            " site=" + ToUtf8(entry.site));
            continue;
        }
        VideoItem item;
        item.id = ToUtf8(entry.detail_id);
        item.title = ToUtf8(entry.title);
        item.site_key = site->key;
        VideoSite use_site = *site;
        VideoDetail detail;
        try {
            detail = FetchDetail(*site, item, mgr.network());
        } catch (const std::exception& e) {
            VideoHistoryLog(std::string("REFRESH fetch-fail id=") +
                            ToUtf8(entry.id) + " " + e.what());
            continue;
        } catch (...) {
            VideoHistoryLog("REFRESH fetch-fail id=" + ToUtf8(entry.id));
            continue;
        }
        if (detail.id.empty()) detail.id = item.id;

        auto filter_playable_lines = [](VideoDetail* d) {
            if (!d) return;
            d->lines.erase(
                std::remove_if(d->lines.begin(), d->lines.end(),
                               [](const VideoLine& line) {
                                   return !LineHasPlayableEpisode(line);
                               }),
                d->lines.end());
        };
        filter_playable_lines(&detail);

        // ★ 2026-12-16：历史里的 site 可能还是「豆瓣片单源」（详情只有
        //   豆瓣资料页），真正播放时是桥层跨源找的其它站。刷新时若原站
        //   剔除死线路后没有可播线路，按片名找其它可播源，并把 site/detail
        //   一并改写成实际源，避免下次打开又从豆瓣源失败。
        bool source_changed = false;
        if (detail.lines.empty()) {
            const std::string want =
                NormalizeTitleForMatch(ToUtf8(entry.title));
            const std::string cur_key =
                site->key.empty() ? site->name : site->key;
            constexpr int kMaxAltSites = 24;
            int tried = 0;
            for (const auto& s : sites) {
                if (tried >= kMaxAltSites) break;
                const std::string sk = s.key.empty() ? s.name : s.key;
                if (sk == cur_key) continue;
                ++tried;
                try {
                    const VideoListing listing = FetchSearch(
                        s, ToUtf8(entry.title), 1, mgr.network());
                    const VideoItem* hit = nullptr;
                    for (const auto& it : listing.items) {
                        if (NormalizeTitleForMatch(it.title) == want) {
                            hit = &it;
                            break;
                        }
                    }
                    if (!hit) continue;
                    VideoDetail alt;
                    try {
                        alt = FetchDetail(s, *hit, mgr.network());
                    } catch (...) {
                        continue;
                    }
                    if (alt.id.empty()) alt.id = hit->id;
                    filter_playable_lines(&alt);
                    if (alt.lines.empty()) continue;
                    use_site = s;
                    detail = std::move(alt);
                    source_changed = true;
                    VideoHistoryLog("REFRESH cross-source id=" +
                                    ToUtf8(entry.id) + " -> " + s.name);
                    break;
                } catch (...) {
                }
            }
        }
        if (detail.lines.empty()) {
            VideoHistoryLog("REFRESH skip no-playable id=" +
                            ToUtf8(entry.id));
            continue;
        }

        int pick = -1;
        for (std::size_t li = 0; li < detail.lines.size(); ++li) {
            if (ToWide(detail.lines[li].name) == entry.line) {
                pick = static_cast<int>(li);
                break;
            }
        }
        if (pick < 0) {
            for (std::size_t li = 0; li < detail.lines.size(); ++li) {
                if (!detail.lines[li].episodes.empty() &&
                    !detail.lines[li].episodes.front().url.empty()) {
                    pick = static_cast<int>(li);
                    break;
                }
            }
        }
        auto episodes = BuildEpisodesForLine(detail, use_site, pick);
        if (episodes.empty()) continue;

        // 允许刷新后的集数少于旧记录：JPJ VIP 线路会把多路片源合并成同一期
        // 的多个版本（7 位日期/8 位日期、完整「期」/拆分「上/下」），
        // DedupeJpjEpisodes 去重后集数会从 114 降到约 62；豆瓣/网盘死线路
        // 已在上面 FilterPlayableLines 剔光并 continue，不需要靠集数拦截。

        bool changed = source_changed ||
                       episodes.size() != entry.episodes.size();
        if (!changed) {
            for (std::size_t i = 0; i < episodes.size(); ++i) {
                if (episodes[i].title != entry.episodes[i].title ||
                    episodes[i].url != entry.episodes[i].url) {
                    changed = true;
                    break;
                }
            }
        }
        const std::wstring new_cover = ToWide(detail.pic);
        if (!changed && (new_cover.empty() || new_cover == entry.cover)) continue;

        std::wstring old_url;
        std::wstring old_title;
        if (entry.current_index >= 0 &&
            entry.current_index < static_cast<int>(entry.episodes.size())) {
            const auto& old =
                entry.episodes[static_cast<std::size_t>(entry.current_index)];
            old_url = old.url;
            old_title = old.title;
        }
        const std::wstring new_line =
            pick >= 0 ? ToWide(detail.lines[static_cast<std::size_t>(pick)].name)
                      : std::wstring();
        const std::wstring new_site =
            source_changed
                ? ToWide(use_site.key.empty() ? use_site.name : use_site.key)
                : std::wstring();
        const std::wstring new_detail =
            source_changed
                ? (detail.id.empty() ? entry.detail_id : ToWide(detail.id))
                : std::wstring();
        if (ApplyRefreshedEpisodes(entry.id, std::move(episodes), new_line,
                                   new_cover, old_url, old_title,
                                   new_site, new_detail)) {
            ++updated;
        }
    }

    VideoHistoryLog("REFRESH done scanned=" + std::to_string(scanned) +
                    " updated=" + std::to_string(updated));
    if (notify && IsWindow(notify))
        PostMessageW(notify, kVideoHistoryRefreshedMessage,
                     static_cast<WPARAM>(updated), 0);
    return updated;
}

bool OpenVideoFromHistory(const std::wstring& id, HWND owner,
                          const skin::BrowserSkin* browser_skin) {
    VideoHistoryEntry entry;
    if (!FindVideoHistory(id, &entry)) {
        VideoHistoryLog("OPEN miss id=" + ToUtf8(id));
        return false;
    }
    VideoHistoryLog("OPEN id=" + ToUtf8(id) + " title=" + ToUtf8(entry.title) +
                    " site=" + ToUtf8(entry.site) +
                    " detail=" + ToUtf8(entry.detail_id) +
                    " eps=" + std::to_string(entry.episodes.size()) +
                    " cur=" + std::to_string(entry.current_index) +
                    " pos=" + std::to_string(entry.position_ms) +
                    " dur=" + std::to_string(entry.duration_ms));

    auto usable = [&entry] {
        if (entry.current_index < 0 ||
            entry.current_index >= static_cast<int>(entry.episodes.size()))
            return false;
        return !entry.episodes[static_cast<std::size_t>(entry.current_index)]
                    .url.empty();
    };

    auto current_is_douban = [&entry] {
        if (entry.current_index < 0 ||
            entry.current_index >= static_cast<int>(entry.episodes.size()))
            return false;
        return IsDoubanReferenceUrl(
            entry.episodes[static_cast<std::size_t>(entry.current_index)].url);
    };

    bool re_resolved = false;
    if ((!usable() || current_is_douban()) && !entry.site.empty()) {
        // 保存的直链全失效 / 历史里没有选集 / 当前是豆瓣资料页：
        // 按站点详情重新解析一次，拿到可播线路。
        try {
            VideoSourceManager mgr(RuntimeDir());
            musicfree::NetworkConfig net;
            net.user_agent =
                L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
                L"(KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36";
            mgr.SetNetworkConfig(std::move(net));
            mgr.LoadCached();
            VideoSite site;
            bool found = false;
            for (const auto& s : mgr.AllSites()) {
                if ((!entry.site.empty() &&
                     (ToWide(s.key) == entry.site || ToWide(s.name) == entry.site))) {
                    site = s;
                    found = true;
                    break;
                }
            }
            if (!found) {
                VideoHistoryLog("RESOLVE site-miss site=" + ToUtf8(entry.site));
            } else {
                VideoItem item;
                item.id = ToUtf8(entry.detail_id);
                item.title = ToUtf8(entry.title);
                item.site_key = site.key;
                VideoDetail detail = FetchDetail(site, item, mgr.network());
                if (detail.id.empty()) detail.id = item.id;
                FilterPlayableLines(&detail);

                // 原站详情剔除豆瓣/网盘后没有可播线路（历史 site 还是
                // 豆瓣片单源）：按片名跨源找一个可播源，并把 site/detail
                // 改写成实际源保存回去。
                bool source_changed = false;
                if (detail.lines.empty()) {
                    const std::string want =
                        NormalizeTitleForMatch(ToUtf8(entry.title));
                    const std::string cur_key =
                        site.key.empty() ? site.name : site.key;
                    const auto all_sites = mgr.AllSites();
                    constexpr int kMaxAltSites = 24;
                    int tried = 0;
                    for (const auto& s : all_sites) {
                        if (tried >= kMaxAltSites) break;
                        const std::string sk = s.key.empty() ? s.name : s.key;
                        if (sk == cur_key) continue;
                        ++tried;
                        try {
                            const VideoListing listing = FetchSearch(
                                s, ToUtf8(entry.title), 1, mgr.network());
                            const VideoItem* hit = nullptr;
                            for (const auto& it : listing.items) {
                                if (NormalizeTitleForMatch(it.title) == want) {
                                    hit = &it;
                                    break;
                                }
                            }
                            if (!hit) continue;
                            VideoDetail alt = FetchDetail(s, *hit, mgr.network());
                            if (alt.id.empty()) alt.id = hit->id;
                            FilterPlayableLines(&alt);
                            if (alt.lines.empty()) continue;
                            site = s;
                            detail = std::move(alt);
                            source_changed = true;
                            VideoHistoryLog("RESOLVE cross-source id=" +
                                            ToUtf8(id) + " -> " + s.name);
                            break;
                        } catch (...) {
                        }
                    }
                }

                int pick = -1;
                for (std::size_t li = 0; li < detail.lines.size(); ++li) {
                    if (ToWide(detail.lines[li].name) == entry.line) {
                        pick = static_cast<int>(li);
                        break;
                    }
                }
                if (pick < 0) {
                    for (std::size_t li = 0; li < detail.lines.size(); ++li) {
                        if (!detail.lines[li].episodes.empty() &&
                            !detail.lines[li].episodes.front().url.empty()) {
                            pick = static_cast<int>(li);
                            break;
                        }
                    }
                }
                auto episodes = BuildEpisodesForLine(detail, site, pick);
                VideoHistoryLog("RESOLVE detail lines=" +
                                std::to_string(detail.lines.size()) +
                                " pick=" + std::to_string(pick) + " eps=" +
                                std::to_string(episodes.size()));
                if (!episodes.empty()) {
                    entry.episodes = std::move(episodes);
                    entry.current_index = 0;
                    entry.position_ms = 0;
                    entry.duration_ms = 0;
                    if (!detail.pic.empty()) entry.cover = ToWide(detail.pic);
                    if (pick >= 0)
                        entry.line = ToWide(detail.lines[static_cast<std::size_t>(pick)].name);
                    if (source_changed) {
                        entry.site = ToWide(site.key.empty() ? site.name
                                                             : site.key);
                        entry.detail_id = ToWide(detail.id);
                    }
                    re_resolved = true;
                }
            }
        } catch (const std::exception& e) {
            VideoHistoryLog(std::string("RESOLVE fail ") + e.what());
        } catch (...) {
            VideoHistoryLog("RESOLVE fail unknown");
        }
    }

    if (!usable()) {
        VideoHistoryLog("OPEN no-playable id=" + ToUtf8(id));
        return false;
    }
    // 当前集是豆瓣资料页时，优先在同集的其它线路里找可播地址；没有就换到
    // 最近的可播集。仍然找不到则返回 false，让播放列表提示换片源，而不是
    // 打开一个只能显示「已跳过」的播放窗。
    {
        auto make_playable = [](VideoPlayerEpisode& ep) {
            if (!IsDoubanReferenceUrl(ep.url)) return true;
            for (const auto& src : ep.sources) {
                if (!IsDoubanReferenceUrl(src.url)) {
                    ep.url = src.url;
                    if (!src.name.empty()) ep.line = src.name;
                    return true;
                }
            }
            return false;
        };
        const int count = static_cast<int>(entry.episodes.size());
        int chosen = -1;
        for (int offset = 0; offset < count; ++offset) {
            const int i = (entry.current_index + offset) % count;
            if (make_playable(entry.episodes[static_cast<std::size_t>(i)])) {
                chosen = i;
                break;
            }
        }
        if (chosen < 0) {
            VideoHistoryLog("OPEN douban-only id=" + ToUtf8(id));
            return false;
        }
        entry.current_index = chosen;
    }
    if (re_resolved) UpsertVideoHistory(entry);

    auto& ep = entry.episodes[static_cast<std::size_t>(entry.current_index)];
    std::vector<VideoPlayerSource> sources = ep.sources;
    const std::wstring line = ep.line.empty() ? entry.line : ep.line;
    if (sources.empty()) sources.push_back({ep.url, line});
    VideoHistoryLog("OPEN play title=" + ToUtf8(entry.title) + " line=" +
                    ToUtf8(line) + " url=" + ToUtf8(ep.url) +
                    " resume=" + std::to_string(entry.position_ms) +
                    " skin=" + (browser_skin ? "1" : "0"));
    ShowVideoPlayer(owner, ep.url, entry.title, line, browser_skin, {}, sources,
                    {}, {}, {}, entry.episodes, entry.position_ms, entry.id);
    return true;
}

}  // namespace ttplayer::video
