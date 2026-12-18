#pragma once

namespace FilesystemAndroid
{
	struct DirEntryInfo
	{
		fs::path path;
		bool isDirectory;
		uint64_t size;
	};

	class FilesystemCallbacks
	{
	  public:
		virtual int OpenContentUri(const fs::path& uri) = 0;
		virtual std::vector<fs::path> ListFiles(const fs::path& uri) = 0;
		virtual bool IsDirectory(const fs::path& uri) = 0;
		virtual bool IsFile(const fs::path& uri) = 0;
		virtual bool Exists(const fs::path& uri) = 0;
		virtual std::vector<DirEntryInfo> ListFilesEx(const fs::path& uri) = 0;
		virtual std::optional<fs::path> ToDirectPath(const fs::path& uri) = 0;
	};

	void SetFilesystemCallbacks(std::shared_ptr<FilesystemCallbacks> filesystemCallbacks);

	int OpenContentUri(const fs::path& uri);

	std::vector<fs::path> ListFiles(const fs::path& uri);

	bool IsDirectory(const fs::path& uri);

	bool IsFile(const fs::path& uri);

	bool Exists(const fs::path& uri);

	// plain file path for a content uri folder if the app may access it directly (all files access), else nullopt
	std::optional<fs::path> ToDirectPath(const fs::path& uri);

	bool IsContentUri(std::string_view uri);

	// --- speed-ups for reading game files through the (slow) storage access framework ---
	// Remembers directory contents and pre-opens files that were used in earlier sessions in background threads.
	void InitPrefetch(const fs::path& historyFile);
	// call for each game folder (content uri) that gets mounted
	void RegisterGameRoot(const fs::path& root);
	enum class EntryKind { Unknown, Missing, File, Directory };
	struct LookupResult
	{
		EntryKind kind = EntryKind::Unknown;
		uint64_t size = 0;
	};
	// answers from the cached directory listings (only for paths inside registered game folders)
	LookupResult Lookup(const fs::path& path);
	std::string GetPrefetchStats();

	inline bool IsContentUri(const fs::path& path)
	{
		return IsContentUri(std::string_view{path.native()});
	}

} // namespace FilesystemAndroid
