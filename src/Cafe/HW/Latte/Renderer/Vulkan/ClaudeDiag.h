#pragma once
#include <atomic>
#include <cstdint>
#include <chrono>

// Diagnostics counters (test build): time the CPU spends waiting for the GPU / for the screen
namespace ClaudeDiag
{
	extern bool detailedLog;                      // heavy measurements (CPU sampling, GPU timestamps, wait statistics); off by default
	extern std::atomic<uint64_t> gpuFenceWaitNs;   // waiting for GPU command buffers to finish
	extern std::atomic<uint64_t> gpuFenceWaitCount;
	extern std::atomic<uint64_t> acquireWaitNs;    // waiting for the next swapchain image (screen / vsync)
	extern std::atomic<uint64_t> presentNs;        // time spent inside vkQueuePresentKHR
	extern std::atomic<uint64_t> presentCount;     // frames presented
	extern std::atomic<uint64_t> renderPassBegins; // render passes started
	extern std::atomic<uint64_t> drawBarriers;     // barriers between draws
	extern std::atomic<uint64_t> uploadHoisted;    // buffer uploads done before the draws (no render pass break)
	extern std::atomic<uint64_t> uploadInline;     // buffer uploads that had to end the render pass
	extern std::atomic<uint64_t> uploadHoistedBytes;
	extern std::atomic<uint64_t> drawDoneCalls;    // GX2DrawDone() calls by the game
	extern std::atomic<uint64_t> drawDoneSyncs;    // of which the GPU thread did a full wait
	extern std::atomic<uint64_t> drawDoneSyncNs;   // time the GPU thread spent in those waits
	extern std::atomic<uint64_t> texDecodeNs;      // time spent converting texture data on the CPU (untile + BC decode)
	extern std::atomic<uint64_t> texUploadNs;      // time spent uploading converted textures to the GPU
	extern std::atomic<uint64_t> texCount;         // number of texture slices converted
	extern std::atomic<uint64_t> texBytes;         // bytes of converted texture data
	extern std::atomic<uint64_t> fsOpenNs;         // time spent opening game files (Android storage access)
	extern std::atomic<uint64_t> fsOpenCount;
	extern std::atomic<uint64_t> fsOpenFailCount;  // opens that found no file
	extern std::atomic<uint64_t> fsReadNs;         // time spent reading game file data
	extern std::atomic<uint64_t> fsReadCount;
	extern std::atomic<uint64_t> fsReadBytes;

	struct ScopedTimer
	{
		std::atomic<uint64_t>& target;
		std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
		explicit ScopedTimer(std::atomic<uint64_t>& t) : target(t) {}
		~ScopedTimer()
		{
			target += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
		}
	};
}

#include <string>
namespace ClaudeDiag
{
	// converted texture data per Latte surface format (bytes uploaded to the GPU)
	void RecordTexFormat(uint32_t latteFormat, uint64_t bytes);
	std::string TakeTexFormatReport(); // returns a summary and resets the counters

	// render pass statistics per kind of render target (Latte thread only)
	uint64_t MakeGroupKey(uint32_t width, uint32_t height, uint32_t colorCount, uint32_t bpp, bool hasDepth);
	void AddGpuTime(uint64_t groupKey, uint64_t ns);
	void NotePassBegin(uint32_t width, uint32_t height, uint32_t colorCount, uint32_t bpp, bool hasDepth);
	void NoteDraw();
	void NoteBarrier();
	void NotePassEnd(const char* file, unsigned line);
	std::string TakeGroupReport(); // returns a summary and resets the counters
}
