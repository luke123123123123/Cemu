#include "FilesystemAndroid.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

#include <boost/iostreams/device/file_descriptor.hpp>
#include <boost/iostreams/stream_buffer.hpp>

using namespace boost::iostreams;

namespace FilesystemAndroid
{
std::shared_ptr<FilesystemCallbacks> g_filesystemCallbacks = nullptr;

void SetFilesystemCallbacks(std::shared_ptr<FilesystemCallbacks> filesystemCallbacks)
{
    g_filesystemCallbacks = std::move(filesystemCallbacks);
}

namespace
{
struct DirInfo
{
    enum Kind { Unknown, Missing, Exists } kind = Unknown;
    std::unordered_map<std::string, std::pair<bool, uint64>> names; // lower-case decoded name -> (isDir, size)
};

std::mutex s_mutex;
std::unordered_map<std::string, std::shared_ptr<DirInfo>> s_dirCache;
std::vector<std::string> s_roots;
std::unordered_map<std::string, std::vector<int>> s_prefetchedFds; // several ready-to-use fds per path (the game opens files repeatedly)
size_t s_prefetchedFdCount = 0;
std::deque<std::string> s_refillQueue;
std::condition_variable s_refillCv;
std::unordered_set<std::string> s_historySet;
fs::path s_historyPath;
std::vector<std::string> s_historyDirs, s_historyFiles;
bool s_historyLoaded = false;
bool s_prefetchStarted = false;
std::atomic<uint32_t> s_statLookupHit{0}, s_statLookupUnknown{0}, s_statPrefetchedOpened{0}, s_statPrefetchHandedOver{0}, s_statSlowOpens{0}, s_statDirsListed{0}, s_statPrefetchFailed{0}, s_statRefilled{0};
std::atomic<bool> s_prefetchDone{false};
constexpr size_t kMaxPrefetchFds = 1200;
constexpr int kInitialCopies = 2;

std::string AsciiLower(std::string s)
{
    for (auto &c : s)
        c = (char)tolower((unsigned char)c);
    return s;
}

std::string PercentDecode(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); i++)
    {
        if (in[i] == '%' && i + 2 < in.size() && isxdigit((unsigned char)in[i + 1]) && isxdigit((unsigned char)in[i + 2]))
        {
            out.push_back((char)std::stoi(in.substr(i + 1, 2), nullptr, 16));
            i += 2;
        }
        else
            out.push_back(in[i]);
    }
    return out;
}

bool IsPlainName(const std::string &n)
{
    return !n.empty() && n.find('%') == std::string::npos;
}

bool UnderRegisteredRoot(const std::string &p)
{
    for (auto &r : s_roots)
    {
        if (p.size() > r.size() && p.compare(0, r.size(), r) == 0 && p[r.size()] == '/')
            return true;
    }
    return false;
}

void AppendHistory(char type, const std::string &path)
{
    // caller holds s_mutex
    if (s_historyPath.empty())
        return;
    std::string key = std::string(1, type) + path;
    if (!s_historySet.insert(key).second)
        return;
    std::ofstream f(s_historyPath, std::ios::app);
    if (f)
        f << type << '\t' << path << '\n';
}

std::shared_ptr<DirInfo> GetDirInfo(const fs::path &dir, int depth)
{
    std::string key = _pathToUtf8(dir);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        auto it = s_dirCache.find(key);
        if (it != s_dirCache.end())
            return it->second;
    }
    auto info = std::make_shared<DirInfo>();
    auto entries = g_filesystemCallbacks->ListFilesEx(dir);
    s_statDirsListed++;
    if (!entries.empty())
    {
        info->kind = DirInfo::Exists;
        for (auto &e : entries)
            info->names[AsciiLower(PercentDecode(_pathToUtf8(e.path.filename())))] = {e.isDirectory, e.size};
    }
    else if (depth < 8 && dir.has_parent_path() && dir.parent_path() != dir)
    {
        // empty listing: either an empty directory or one that does not exist. Ask the parent.
        auto parentInfo = GetDirInfo(dir.parent_path(), depth + 1);
        std::string name = _pathToUtf8(dir.filename());
        if (parentInfo->kind == DirInfo::Missing)
            info->kind = DirInfo::Missing;
        else if (parentInfo->kind == DirInfo::Exists && IsPlainName(name))
        {
            auto it = parentInfo->names.find(AsciiLower(name));
            if (it == parentInfo->names.end())
                info->kind = DirInfo::Missing;
            else if (it->second.first)
                info->kind = DirInfo::Exists; // existing but empty directory
        }
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    auto ins = s_dirCache.emplace(key, info);
    if (ins.second && info->kind != DirInfo::Unknown)
        AppendHistory('D', key);
    return ins.first->second;
}

void PrefetchWorkerMain()
{
    std::this_thread::sleep_for(std::chrono::milliseconds(1000)); // let all game folders (base/update/DLC) get mounted first
    std::vector<std::string> dirs, files;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        for (auto &d : s_historyDirs)
            if (UnderRegisteredRoot(d + "/x"))
                dirs.push_back(d);
        for (auto &f : s_historyFiles)
            if (UnderRegisteredRoot(f))
                files.push_back(f);
    }
    constexpr int kThreads = 3;
    std::atomic<size_t> nextDir{0}, nextFile{0};
    std::atomic<int> dirThreadsDone{0};
    auto worker = [&]() {
        for (;;)
        {
            size_t i = nextDir++;
            if (i >= dirs.size())
                break;
            GetDirInfo(_utf8ToPath(dirs[i]), 0);
        }
        for (;;)
        {
            size_t i = nextFile++;
            if (i >= files.size())
                break;
            for (int copy = 0; copy < kInitialCopies; copy++)
            {
                {
                    std::lock_guard<std::mutex> lock(s_mutex);
                    if (s_prefetchedFdCount >= kMaxPrefetchFds)
                        return;
                }
                int fd = g_filesystemCallbacks->OpenContentUri(_utf8ToPath(files[i]));
                if (fd < 0)
                {
                    s_statPrefetchFailed++;
                    break;
                }
                std::lock_guard<std::mutex> lock(s_mutex);
                s_prefetchedFds[files[i]].push_back(fd);
                s_prefetchedFdCount++;
                s_statPrefetchedOpened++;
            }
        }
    };
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; t++)
        threads.emplace_back(worker);
    for (auto &t : threads)
        t.join();
    s_prefetchDone = true;
    // keep refilling: whenever the game takes a pre-opened file, open a new copy for the next time it is needed
    for (;;)
    {
        std::string path;
        {
            std::unique_lock<std::mutex> lock(s_mutex);
            s_refillCv.wait(lock, [] { return !s_refillQueue.empty(); });
            path = std::move(s_refillQueue.front());
            s_refillQueue.pop_front();
            if (s_prefetchedFdCount >= kMaxPrefetchFds)
                continue;
        }
        int fd = g_filesystemCallbacks->OpenContentUri(_utf8ToPath(path));
        if (fd < 0)
            continue;
        std::lock_guard<std::mutex> lock(s_mutex);
        s_prefetchedFds[path].push_back(fd);
        s_prefetchedFdCount++;
        s_statRefilled++;
    }
}
} // namespace

void InitPrefetch(const fs::path &historyFile)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_historyPath = historyFile;
    if (s_historyLoaded)
        return;
    s_historyLoaded = true;
    std::ifstream f(historyFile);
    std::string line;
    size_t n = 0;
    while (std::getline(f, line) && n++ < 20000)
    {
        if (line.size() < 3 || line[1] != '\t')
            continue;
        std::string path = line.substr(2);
        if (line[0] == 'D')
        {
            s_historyDirs.push_back(path);
            s_historySet.insert("D" + path);
        }
        else if (line[0] == 'F')
        {
            s_historyFiles.push_back(path);
            s_historySet.insert("F" + path);
        }
    }
}

void RegisterGameRoot(const fs::path &root)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    std::string r = _pathToUtf8(root);
    while (!r.empty() && r.back() == '/')
        r.pop_back();
    if (std::find(s_roots.begin(), s_roots.end(), r) == s_roots.end())
        s_roots.push_back(r);
    if (!s_prefetchStarted && g_filesystemCallbacks)
    {
        s_prefetchStarted = true;
        std::thread(PrefetchWorkerMain).detach();
    }
}

LookupResult Lookup(const fs::path &path)
{
    LookupResult res;
    if (!g_filesystemCallbacks)
        return res;
    std::string full = _pathToUtf8(path);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!UnderRegisteredRoot(full))
            return res;
    }
    std::string name = _pathToUtf8(path.filename());
    if (!IsPlainName(name))
    {
        s_statLookupUnknown++;
        return res;
    }
    auto info = GetDirInfo(path.parent_path(), 0);
    if (info->kind == DirInfo::Missing)
        res.kind = EntryKind::Missing;
    else if (info->kind == DirInfo::Exists)
    {
        auto it = info->names.find(AsciiLower(name));
        if (it == info->names.end())
            res.kind = EntryKind::Missing;
        else
        {
            res.kind = it->second.first ? EntryKind::Directory : EntryKind::File;
            res.size = it->second.second;
        }
    }
    if (res.kind == EntryKind::Unknown)
        s_statLookupUnknown++;
    else
        s_statLookupHit++;
    return res;
}

std::string GetPrefetchStats()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return fmt::format("lookups answered from cache={}, unknown={}, dirs listed={}, files pre-opened={} (failed {}, handed to game {}, still waiting {}, refilled {}, done={}), slow opens={}",
                       s_statLookupHit.load(), s_statLookupUnknown.load(), s_statDirsListed.load(), s_statPrefetchedOpened.load(), s_statPrefetchFailed.load(),
                       s_statPrefetchHandedOver.load(), s_prefetchedFdCount, s_statRefilled.load(), s_prefetchDone.load(), s_statSlowOpens.load());
}

int OpenContentUri(const fs::path &uri)
{
    if (!g_filesystemCallbacks)
        return -1;
    std::string key = _pathToUtf8(uri);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        auto it = s_prefetchedFds.find(key);
        if (it != s_prefetchedFds.end() && !it->second.empty())
        {
            int fd = it->second.back();
            it->second.pop_back();
            s_prefetchedFdCount--;
            s_statPrefetchHandedOver++;
            if (s_prefetchDone)
            {
                s_refillQueue.push_back(key);
                s_refillCv.notify_one();
            }
            return fd;
        }
        // not ready (yet): make sure a copy exists for next time
        if (s_prefetchDone && UnderRegisteredRoot(key) && s_historySet.count("F" + key))
        {
            s_refillQueue.push_back(key);
            s_refillCv.notify_one();
        }
    }
    int fd = g_filesystemCallbacks->OpenContentUri(uri);
    s_statSlowOpens++;
    if (fd >= 0)
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (UnderRegisteredRoot(key))
            AppendHistory('F', key);
    }
    return fd;
}

std::vector<fs::path> ListFiles(const fs::path &uri)
{
    if (g_filesystemCallbacks)
        return g_filesystemCallbacks->ListFiles(uri);
    return {};
}

bool IsDirectory(const fs::path &uri)
{
    auto r = Lookup(uri);
    if (r.kind == EntryKind::Directory)
        return true;
    if (r.kind == EntryKind::File || r.kind == EntryKind::Missing)
        return false;
    if (g_filesystemCallbacks)
        return g_filesystemCallbacks->IsDirectory(uri);
    return false;
}

bool IsFile(const fs::path &uri)
{
    auto r = Lookup(uri);
    if (r.kind == EntryKind::File)
        return true;
    if (r.kind == EntryKind::Directory)
        return false;
    if (g_filesystemCallbacks)
        return g_filesystemCallbacks->IsFile(uri);
    return false;
}

bool Exists(const fs::path &uri)
{
    auto r = Lookup(uri);
    if (r.kind == EntryKind::File || r.kind == EntryKind::Directory)
        return true;
    if (r.kind == EntryKind::Missing)
        return false;
    if (g_filesystemCallbacks)
        return g_filesystemCallbacks->Exists(uri);
    return false;
}

std::optional<fs::path> ToDirectPath(const fs::path &uri)
{
    if (g_filesystemCallbacks)
        return g_filesystemCallbacks->ToDirectPath(uri);
    return std::nullopt;
}

bool IsContentUri(std::string_view uri)
{
    static constexpr auto content = "content://";
    return uri.starts_with(content);
}

}  // namespace FilesystemAndroid