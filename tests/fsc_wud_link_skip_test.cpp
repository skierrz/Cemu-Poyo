// Regression test for FSCDeviceWUD directory enumeration skipping FST FLAG_LINK entries.
// Compiles src/Cafe/Filesystem/fsc.cpp + src/Cafe/Filesystem/fscDeviceWud.cpp directly against
// a deterministic synthetic FSTVolume containing normal files/dirs plus FLAG_LINK tombstones
// (as found in retail Wii U Update WUP FSTs like Smash 4 Update v304 0005000e10144f00).

#include "Common/precompiled.h"
#include "Cafe/Filesystem/fsc.h"
#include "Cafe/Filesystem/FST/FST.h"

uint64 s_loggingFlagMask = 0;
bool cemuLog_log(LogType /*type*/, std::string_view /*textMsg*/)
{
	return false;
}

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
	int g_failures = 0;

	void Check(bool cond, const char* expr, const char* msg, int line)
	{
		if (!cond)
		{
			std::fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, line, msg, expr);
			++g_failures;
		}
	}

#define CHECK(cond, msg) Check((cond), #cond, (msg), __LINE__)

	struct MockNode
	{
		std::string name;
		std::string fullPath;
		bool isDir = false;
		bool isLink = false;
		uint32 parentIndex = 0;
		uint32 endIndex = 0;
		std::string content;
	};

	std::vector<MockNode> g_nodes;
	std::unordered_map<std::string, uint32> g_pathToIndex;

	std::string NormalizeMockPath(std::string_view p)
	{
		std::string s(p);
		while (!s.empty() && s.front() == '/')
			s.erase(s.begin());
		while (!s.empty() && s.back() == '/')
			s.pop_back();
		return s;
	}

	void BuildSyntheticUpdateFst()
	{
		g_nodes.clear();
		g_pathToIndex.clear();
		// Tree layout (matching Wii U FST preorder DFS indices):
		// 0: "" (root dir, end=8)
		// 1: "code" (dir, end=3)
		// 2:   "app.xml" (file)
		// 3: "content" (dir, end=8)
		// 4:   "deleted_base_dir" (FLAG_LINK dir, end=5)
		// 5:   "deleted_base_file.bin" (FLAG_LINK file)
		// 6:   "patch" (dir, end=8)
		// 7:     "resource" (file)
		g_nodes = {
			{ "", "", true, false, 0, 8, "" },
			{ "code", "code", true, false, 0, 3, "" },
			{ "app.xml", "code/app.xml", false, false, 1, 0, "<app/>" },
			{ "content", "content", true, false, 0, 8, "" },
			{ "deleted_base_dir", "content/deleted_base_dir", true, true, 3, 5, "" },
			{ "deleted_base_file.bin", "content/deleted_base_file.bin", false, true, 3, 0, "" },
			{ "patch", "content/patch", true, false, 3, 8, "" },
			{ "resource", "content/patch/resource", false, false, 6, 0, "RF06_TEST_DATA" },
		};
		for (uint32 i = 0; i < g_nodes.size(); ++i)
			g_pathToIndex[g_nodes[i].fullPath] = i;
	}
} // namespace

// Deterministic FSTVolume method implementations backing fscDeviceWud.cpp in this test binary.
bool FSTVolume::OpenFile(std::string_view path, FSTFileHandle& fileHandleOut, bool openOnlyFiles)
{
	const std::string key = NormalizeMockPath(path);
	auto it = g_pathToIndex.find(key);
	if (it == g_pathToIndex.end())
		return false;
	if (openOnlyFiles && g_nodes[it->second].isDir)
		return false;
	fileHandleOut.m_fstIndex = it->second;
	return true;
}

bool FSTVolume::IsDirectory(const FSTFileHandle& fileHandle) const
{
	return fileHandle.m_fstIndex < g_nodes.size() && g_nodes[fileHandle.m_fstIndex].isDir;
}

bool FSTVolume::IsFile(const FSTFileHandle& fileHandle) const
{
	return fileHandle.m_fstIndex < g_nodes.size() && !g_nodes[fileHandle.m_fstIndex].isDir;
}

bool FSTVolume::HasLinkFlag(const FSTFileHandle& fileHandle) const
{
	return fileHandle.m_fstIndex < g_nodes.size() && g_nodes[fileHandle.m_fstIndex].isLink;
}

std::string_view FSTVolume::GetName(const FSTFileHandle& fileHandle) const
{
	if (fileHandle.m_fstIndex >= g_nodes.size())
		return "";
	return g_nodes[fileHandle.m_fstIndex].name;
}

uint32 FSTVolume::GetFileSize(const FSTFileHandle& fileHandle) const
{
	if (fileHandle.m_fstIndex >= g_nodes.size() || g_nodes[fileHandle.m_fstIndex].isDir)
		return 0;
	return static_cast<uint32>(g_nodes[fileHandle.m_fstIndex].content.size());
}

uint32 FSTVolume::ReadFile(FSTFileHandle& fileHandle, uint32 offset, uint32 size, void* dataOut)
{
	if (fileHandle.m_fstIndex >= g_nodes.size())
		return 0;
	const auto& content = g_nodes[fileHandle.m_fstIndex].content;
	if (offset >= content.size())
		return 0;
	const uint32 avail = static_cast<uint32>(content.size() - offset);
	const uint32 toCopy = std::min(avail, size);
	std::memcpy(dataOut, content.data() + offset, toCopy);
	return toCopy;
}

bool FSTVolume::OpenDirectoryIterator(std::string_view path, FSTDirectoryIterator& directoryIteratorOut)
{
	FSTFileHandle h{};
	if (!OpenFile(path, h, false) || !IsDirectory(h))
		return false;
	directoryIteratorOut.dirHandle = h;
	directoryIteratorOut.startIndex = h.m_fstIndex + 1;
	directoryIteratorOut.endIndex = g_nodes[h.m_fstIndex].endIndex;
	directoryIteratorOut.currentIndex = directoryIteratorOut.startIndex;
	return true;
}

bool FSTVolume::Next(FSTDirectoryIterator& directoryIterator, FSTFileHandle& fileHandleOut)
{
	if (directoryIterator.currentIndex >= directoryIterator.endIndex)
		return false;
	fileHandleOut.m_fstIndex = directoryIterator.currentIndex;
	if (g_nodes[directoryIterator.currentIndex].isDir)
		directoryIterator.currentIndex = g_nodes[directoryIterator.currentIndex].endIndex;
	else
		directoryIterator.currentIndex++;
	return true;
}

FSTVolume::~FSTVolume() = default;

namespace
{
	bool WalkAndReadAll(const std::string& fscDir, std::vector<std::string>& seenFilesOut)
	{
		sint32 status = FSC_STATUS_OK;
		std::unique_ptr<FSCVirtualFile> vfDir(fsc_openDirIterator(fscDir.c_str(), &status));
		if (!vfDir)
			return false;
		FSCDirEntry entry{};
		while (fsc_nextDir(vfDir.get(), &entry))
		{
			if (entry.isDirectory)
			{
				if (!WalkAndReadAll(fscDir + entry.path + "/", seenFilesOut))
					return false;
			}
			else if (entry.isFile)
			{
				const std::string full = fscDir + entry.path;
				std::unique_ptr<FSCVirtualFile> vf(
					fsc_open(full.c_str(), FSC_ACCESS_FLAG::OPEN_FILE | FSC_ACCESS_FLAG::READ_PERMISSION, &status));
				if (!vf)
					return false;
				const uint64 sz = vf->fscQueryValueU64(FSC_QUERY_SIZE);
				std::string buf(static_cast<size_t>(sz), '\0');
				if (sz > 0)
				{
					const uint32 got = vf->fscReadData(buf.data(), static_cast<uint32>(sz));
					if (got != sz)
						return false;
				}
				seenFilesOut.push_back(full + "=" + buf);
			}
		}
		return true;
	}
} // namespace

int main()
{
	fsc_init();
	BuildSyntheticUpdateFst();
	FSTVolume vol;
	CHECK(FSCDeviceWUD_Mount("/internal/testWup/", "", &vol, FSC_PRIORITY_BASE),
		"FSCDeviceWUD_Mount mounts synthetic WUP Update FST");

	std::vector<std::string> seenFiles;
	CHECK(WalkAndReadAll("/internal/testWup/", seenFiles),
		"Recursive WUP enumeration & file read succeeds when FLAG_LINK dir/file tombstones exist");
	CHECK(seenFiles.size() == 2, "Exactly 2 real non-link files enumerated");
	if (seenFiles.size() == 2)
	{
		CHECK(seenFiles[0] == "/internal/testWup/code/app.xml=<app/>", "code/app.xml read accurately");
		CHECK(seenFiles[1] == "/internal/testWup/content/patch/resource=RF06_TEST_DATA",
			"content/patch/resource read accurately");
	}

	// Verify FLAG_LINK paths remain unopenable directly (matching fscDeviceOpenByPath semantics)
	sint32 status = FSC_STATUS_OK;
	CHECK(fsc_open("/internal/testWup/content/deleted_base_file.bin",
		      FSC_ACCESS_FLAG::OPEN_FILE | FSC_ACCESS_FLAG::READ_PERMISSION, &status) == nullptr,
		"FLAG_LINK file still fails direct open with FILE_NOT_FOUND");
	CHECK(fsc_openDirIterator("/internal/testWup/content/deleted_base_dir/", &status) == nullptr,
		"FLAG_LINK directory still fails direct openDirIterator with FILE_NOT_FOUND");

	fsc_unmount("/internal/testWup/", FSC_PRIORITY_BASE);
	if (g_failures > 0)
	{
		std::fprintf(stderr, "CemuFscWudLinkSkipTest: %d failure(s)\n", g_failures);
		return 1;
	}
	std::printf("CemuFscWudLinkSkipTest: ALL CHECKS PASSED\n");
	return 0;
}
