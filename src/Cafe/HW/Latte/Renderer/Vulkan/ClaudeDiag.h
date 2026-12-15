#pragma once
#include <atomic>
#include <cstdint>
#include <chrono>

// Diagnostics counters (test build): time the CPU spends waiting for the GPU / for the screen
namespace ClaudeDiag
{
	extern std::atomic<uint64_t> gpuFenceWaitNs;   // waiting for GPU command buffers to finish
	extern std::atomic<uint64_t> gpuFenceWaitCount;
	extern std::atomic<uint64_t> acquireWaitNs;    // waiting for the next swapchain image (screen / vsync)
	extern std::atomic<uint64_t> presentNs;        // time spent inside vkQueuePresentKHR
	extern std::atomic<uint64_t> presentCount;     // frames presented
	extern std::atomic<uint64_t> renderPassBegins; // render passes started
	extern std::atomic<uint64_t> drawBarriers;     // barriers between draws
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
	// render pass bookkeeping: who ends passes, why new passes start, and their sizes
	void RecordPassEnd(const char* file, unsigned line);
	void RecordPassBegin(uint32_t width, uint32_t height, int reason, const std::string& description); // reason: 0 = after pass ended elsewhere, 1 = different framebuffer, 2 = same framebuffer restarted
	std::string TakePassReport(); // returns a summary and resets the counters
}
