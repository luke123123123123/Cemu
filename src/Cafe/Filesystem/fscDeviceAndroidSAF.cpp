#include "Cafe/Filesystem/fscDeviceAndroidSAF.h"

#include "Cafe/Filesystem/fsc.h"
#include "Common/FileStream.h"
#include "Common/android/FilesystemAndroid.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/ClaudeDiag.h"
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

FSCVirtualFile_AndroidSAF::~FSCVirtualFile_AndroidSAF()
{
	if (m_type == FSC_TYPE_FILE)
		delete m_fs;
}

sint32 FSCVirtualFile_AndroidSAF::fscGetType()
{
	return m_type;
}

uint32 FSCVirtualFile_AndroidSAF::fscDeviceAndroidSAFFSFile_getFileSize()
{
	if (m_type == FSC_TYPE_FILE)
	{
		if (m_fileSize > 0xFFFFFFFFULL)
			cemu_assert_suspicious(); // files larger than 4GB are not supported by Wii U filesystem
		return (uint32)m_fileSize;
	}
	return 0;
}

uint64 FSCVirtualFile_AndroidSAF::fscQueryValueU64(uint32 id)
{
	if (m_type == FSC_TYPE_FILE)
	{
		if (id == FSC_QUERY_SIZE)
			return fscDeviceAndroidSAFFSFile_getFileSize();
		else if (id == FSC_QUERY_WRITEABLE)
			return m_isWritable;
		else
			cemu_assert_unimplemented();
	}
	else if (m_type == FSC_TYPE_DIRECTORY)
	{
		if (id == FSC_QUERY_SIZE)
			return fscDeviceAndroidSAFFSFile_getFileSize();
		else
			cemu_assert_unimplemented();
	}
	cemu_assert_unimplemented();
	return 0;
}

uint32 FSCVirtualFile_AndroidSAF::fscWriteData(void* buffer, uint32 size)
{
	cemu_assert_error();
	return 0;
}

uint32 FSCVirtualFile_AndroidSAF::fscReadData(void* buffer, uint32 size)
{
	if (m_type != FSC_TYPE_FILE)
		return 0;
	if (size >= (2UL * 1024UL * 1024UL * 1024UL))
	{
		cemu_assert_suspicious();
		return 0;
	}
	uint32 bytesLeft = (uint32)(m_fileSize - m_seek);
	bytesLeft = std::min(bytesLeft, 0x7FFFFFFFu);
	sint32 bytesToRead = std::min(bytesLeft, size);
	uint32 bytesRead;
	{
		ClaudeDiag::ScopedTimer claudeReadTimer(ClaudeDiag::fsReadNs);
		bytesRead = m_fs->readData(buffer, bytesToRead);
	}
	ClaudeDiag::fsReadCount++;
	ClaudeDiag::fsReadBytes += bytesRead;
	m_seek += bytesRead;
	return bytesRead;
}

void FSCVirtualFile_AndroidSAF::fscSetSeek(uint64 seek)
{
	if (m_type != FSC_TYPE_FILE)
		return;
	this->m_seek = seek;
	cemu_assert_debug(seek <= m_fileSize);
	m_fs->SetPosition(seek);
}

uint64 FSCVirtualFile_AndroidSAF::fscGetSeek()
{
	if (m_type != FSC_TYPE_FILE)
		return 0;
	return m_seek;
}

void FSCVirtualFile_AndroidSAF::fscSetFileLength(uint64 endOffset)
{
	if (m_type != FSC_TYPE_FILE)
		return;
	m_fs->SetPosition(endOffset);
	bool r = m_fs->SetEndOfFile();
	m_seek = std::min(m_seek, endOffset);
	m_fileSize = m_seek;
	m_fs->SetPosition(m_seek);
	if (!r)
		cemuLog_log(LogType::Force, "fscSetFileLength: Failed to set size to 0x{:x}", endOffset);
}

bool FSCVirtualFile_AndroidSAF::fscDirNext(FSCDirEntry* dirEntry)
{
	if (m_type != FSC_TYPE_DIRECTORY)
		return false;

	if (!m_files)
	{
		// init iterator on first iteration attempt
		m_files = std::make_unique<std::vector<fs::path>>(FilesystemAndroid::ListFiles(*m_path));
		m_filesIterator = m_files->begin();
		if (!m_files)
		{
			cemuLog_log(LogType::Force, "Failed to iterate directory: {}", _pathToUtf8(*m_path));
			return false;
		}
	}
	if (m_filesIterator == m_files->end())
		return false;

	const fs::path& file = *m_filesIterator;

	std::string fileName = file.filename().generic_string();
	if (fileName.size() >= sizeof(dirEntry->path) - 1)
		fileName.resize(sizeof(dirEntry->path) - 1);
	strncpy(dirEntry->path, fileName.data(), sizeof(dirEntry->path));
	if (FilesystemAndroid::IsDirectory(file))
	{
		dirEntry->isDirectory = true;
		dirEntry->isFile = false;
		dirEntry->fileSize = 0;
	}
	else
	{
		dirEntry->isDirectory = false;
		dirEntry->isFile = true;
		dirEntry->fileSize = 0;
		auto fs = FileStream::openFile2(file);
		if (fs)
		{
			dirEntry->fileSize = fs->GetSize();
			delete fs;
		}
	}
	m_filesIterator++;
	return true;
}

namespace
{
	// Android's storage access (SAF) is very slow when asked to open a file that does not exist (an exception
	// is thrown per probe, ~30 ms each). The game probes many optional files, so we list each directory once
	// and answer "does not exist" from memory.
	struct DirState
	{
		enum Kind { Unknown, Missing, Exists } kind = Unknown;
		std::unordered_set<std::string> names; // lower-case entry names (only for Exists)
	};
	std::mutex s_dirCacheMutex;
	std::unordered_map<std::string, std::shared_ptr<DirState>> s_dirCache;
	std::atomic<uint32> s_fastMissing{0}, s_slowUnsafeName{0}, s_slowUnknownDir{0}, s_slowPresent{0}, s_slowLogged{0};

	std::string AsciiLower(std::string s)
	{
		for (auto& c : s)
			c = (char)tolower((unsigned char)c);
		return s;
	}

	// requested names must be plain (no '%'): the listing returns URI-encoded names that we decode before comparing
	bool IsSafeName(const std::string& n)
	{
		return !n.empty() && n.find('%') == std::string::npos;
	}

	std::string PercentDecode(const std::string& in)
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

	// caller holds the mutex
	std::shared_ptr<DirState> GetDirState(const fs::path& dir, int depth)
	{
		std::string key = _pathToUtf8(dir);
		auto it = s_dirCache.find(key);
		if (it != s_dirCache.end())
			return it->second;
		auto st = std::make_shared<DirState>();
		auto listed = FilesystemAndroid::ListFiles(dir);
		if (!listed.empty())
		{
			st->kind = DirState::Exists;
			for (auto& f : listed)
				st->names.insert(AsciiLower(PercentDecode(_pathToUtf8(f.filename()))));
		}
		else if (depth < 8 && dir.has_parent_path() && dir.parent_path() != dir)
		{
			// empty listing: either the directory is empty or it does not exist. Ask the parent.
			auto ps = GetDirState(dir.parent_path(), depth + 1);
			std::string name = PercentDecode(_pathToUtf8(dir.filename()));
			if (ps->kind == DirState::Missing)
				st->kind = DirState::Missing;
			else if (ps->kind == DirState::Exists && IsSafeName(name))
				st->kind = (ps->names.find(AsciiLower(name)) == ps->names.end()) ? DirState::Missing : DirState::Exists;
		}
		s_dirCache[key] = st;
		return st;
	}

	// returns true only if we are sure the file/dir does not exist
	bool SAFKnownMissing(const fs::path& path)
	{
		std::string full = _pathToUtf8(path);
		if (!FilesystemAndroid::IsContentUri(std::string_view(full)))
			return false;
		std::string name = _pathToUtf8(path.filename());
		const char* reason = nullptr;
		if (!IsSafeName(name))
			reason = "unsafe name";
		else
		{
			std::lock_guard<std::mutex> lock(s_dirCacheMutex);
			auto st = GetDirState(path.parent_path(), 0);
			if (st->kind == DirState::Missing)
			{
				s_fastMissing++;
				return true;
			}
			if (st->kind == DirState::Exists)
			{
				if (st->names.find(AsciiLower(name)) == st->names.end())
				{
					s_fastMissing++;
					return true;
				}
				s_slowPresent++;
				return false;
			}
			reason = "unknown dir";
		}
		if (reason[0] == 'u' && reason[1] == 'n' && reason[2] == 's')
			s_slowUnsafeName++;
		else
			s_slowUnknownDir++;
		if (s_slowLogged++ < 40)
		{
			std::string tail = full.size() > 110 ? full.substr(full.size() - 110) : full;
			cemuLog_log(LogType::Force, "SAF slow path ({}): ...{}", reason, tail);
		}
		return false;
	}
}

FSCVirtualFile* FSCVirtualFile_AndroidSAF::OpenFile(const fs::path& path, FSC_ACCESS_FLAG accessFlags, sint32& fscStatus)
{
	if (!HAS_FLAG(accessFlags, FSC_ACCESS_FLAG::OPEN_FILE) && !HAS_FLAG(accessFlags, FSC_ACCESS_FLAG::OPEN_DIR))
		cemu_assert_debug(false); // not allowed. At least one of both flags must be set

	cemu_assert_debug(!HAS_FLAG(accessFlags, FSC_ACCESS_FLAG::WRITE_PERMISSION)); // writing not supported with SAF

	ClaudeDiag::ScopedTimer claudeOpenTimer(ClaudeDiag::fsOpenNs);
	ClaudeDiag::fsOpenCount++;
	if (SAFKnownMissing(path))
	{
		fscStatus = FSC_STATUS_FILE_NOT_FOUND;
		ClaudeDiag::fsOpenFailCount++;
		return nullptr;
	}
	// attempt to open as file
	if (HAS_FLAG(accessFlags, FSC_ACCESS_FLAG::OPEN_FILE))
	{
		FileStream* fs = FileStream::openFile2(path);
		if (fs)
		{
			FSCVirtualFile_AndroidSAF* vf = new FSCVirtualFile_AndroidSAF(FSC_TYPE_FILE);
			vf->m_fs = fs;
			vf->m_isWritable = false;
			vf->m_fileSize = fs->GetSize();
			fscStatus = FSC_STATUS_OK;
			return vf;
		}
	}

	// attempt to open as directory
	if (HAS_FLAG(accessFlags, FSC_ACCESS_FLAG::OPEN_DIR))
	{
		bool isExistingDir = FilesystemAndroid::Exists(path);
		if (isExistingDir)
		{
			FSCVirtualFile_AndroidSAF* vf = new FSCVirtualFile_AndroidSAF(FSC_TYPE_DIRECTORY);
			vf->m_path.reset(new std::filesystem::path(path));
			fscStatus = FSC_STATUS_OK;
			return vf;
		}
	}
	fscStatus = FSC_STATUS_FILE_NOT_FOUND;
	ClaudeDiag::fsOpenFailCount++;
	{
		static std::atomic<uint32> s_slowFailLogged{0};
		if (s_slowFailLogged++ < 40)
		{
			std::string full = _pathToUtf8(path);
			std::string tail = full.size() > 110 ? full.substr(full.size() - 110) : full;
			cemuLog_log(LogType::Force, "SAF slow not-found: ...{} (fast answers so far={}, unsafe name={}, unknown dir={}, in listing={})", tail, s_fastMissing.load(), s_slowUnsafeName.load(), s_slowUnknownDir.load(), s_slowPresent.load());
		}
	}
	return nullptr;
}

/* Device implementation */

class fscDeviceAndroidSAFFSC : public fscDeviceC
{
  public:
	FSCVirtualFile* fscDeviceOpenByPath(std::string_view path, FSC_ACCESS_FLAG accessFlags, void* ctx, sint32* fscStatus) override
	{
		*fscStatus = FSC_STATUS_OK;
		FSCVirtualFile* vf = FSCVirtualFile_AndroidSAF::OpenFile(_utf8ToPath(path), accessFlags, *fscStatus);
		cemu_assert_debug((bool)vf == (*fscStatus == FSC_STATUS_OK));
		return vf;
	}

	// singleton
  public:
	static fscDeviceAndroidSAFFSC& instance()
	{
		static fscDeviceAndroidSAFFSC _instance;
		return _instance;
	}
};

bool FSCDeviceAndroidSAF_Mount(std::string_view mountPath, std::string_view hostTargetPath, sint32 priority)
{
	return fsc_mount(mountPath, hostTargetPath, &fscDeviceAndroidSAFFSC::instance(), nullptr, priority) == FSC_STATUS_OK;
}
