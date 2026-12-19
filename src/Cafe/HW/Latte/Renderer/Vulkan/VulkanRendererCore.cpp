#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include <chrono>
#include "Cafe/HW/Latte/Renderer/Vulkan/ClaudeDiag.h"
std::string ClaudeWait_TakeReport();
#include <mutex>
#include <map>
#include <vector>
#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <bit>
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanAPI.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/LatteTextureVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/RendererShaderVk.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineCompiler.h"

#include "Cafe/HW/Latte/Core/LattePerformanceMonitor.h"
#include "Cafe/HW/Latte/Core/LatteShader.h"
#include "Cafe/HW/Latte/Core/FetchShader.h"
#include "Cafe/HW/Latte/Core/LatteIndices.h"
#include "Cafe/OS/libs/gx2/GX2.h"
#include "imgui/imgui_impl_vulkan.h"
#include "Cafe/GameProfile/GameProfile.h"
#include "util/helpers/helpers.h"

extern bool hasValidFramebufferAttached;

// includes only states that may change during minimal drawcalls
uint64 VulkanRenderer::draw_calculateMinimalGraphicsPipelineHash(const LatteFetchShader* fetchShader, const LatteContextRegister& lcr)
{
	uint64 stateHash = 0;

	// fetch shader
	for (auto& group : fetchShader->bufferGroups)
	{
		uint32 bufferStride = group.getCurrentBufferStride(lcr.GetRawView());
		stateHash = std::rotl<uint64>(stateHash, 7);
		stateHash += bufferStride * 3;
	}

	stateHash += fetchShader->getVkPipelineHashFragment();
	stateHash = std::rotl<uint64>(stateHash, 7);

	stateHash += lcr.GetRawView()[mmVGT_PRIMITIVE_TYPE];
	stateHash = std::rotl<uint64>(stateHash, 7);

	stateHash += lcr.GetRawView()[mmVGT_STRMOUT_EN];
	stateHash = std::rotl<uint64>(stateHash, 7);

	if(lcr.PA_CL_CLIP_CNTL.get_DX_RASTERIZATION_KILL())
		stateHash += 0x333333;

	return stateHash;
}

uint64 VulkanRenderer::draw_calculateGraphicsPipelineHash(const LatteFetchShader* fetchShader, const LatteDecompilerShader* vertexShader, const LatteDecompilerShader* geometryShader, const LatteDecompilerShader* pixelShader, const VKRObjectRenderPass* renderPassObj, const LatteContextRegister& lcr)
{
	// note: vertexShader references a fetchShader (vertexShader->fetchShader) but it's not necessarily the one that is currently active
	// this is because we try to separate dynamic state (mainly attribute offsets) from the actual attribute data layout and mapping (types and slots)
	// on Vulkan this causes issues because we bake the attribute offsets, which may not match vertexShader->compatibleFetchShader, into the pipeline
	// To avoid issues always use the active fetch shader. Not the one associated with the vertexShader object
	// note 2:
	// there is a secondary issue where we dont store all fetch shaders into the pipeline cache (only a single fetch shader is tied to each stored vertex shader)
	// but we can probably trust drivers to not require pipeline recompilation if only the offsets differ
	// An alternative would be to use VK_EXT_vertex_input_dynamic_state but it comes with minor overhead
	// Regardless, the extension is not well supported as of writing this (July 2021, only 10% of GPUs support it on Windows. Nvidia only)

	cemu_assert_debug(vertexShader->compatibleFetchShader->key == fetchShader->key); // fetch shaders must be layout compatible, but may have different offsets

	uint64 stateHash;
	stateHash = draw_calculateMinimalGraphicsPipelineHash(fetchShader, lcr);
	stateHash = (stateHash >> 8) + (stateHash * 0x370531ull) % 0x7F980D3BF9B4639Dull;

	uint32* ctxRegister = lcr.GetRawView();

	if (vertexShader)
		stateHash += vertexShader->baseHash;

	stateHash = std::rotl<uint64>(stateHash, 13);

	if (geometryShader)
		stateHash += geometryShader->baseHash;

	stateHash = std::rotl<uint64>(stateHash, 13);

	if (pixelShader)
		stateHash += pixelShader->baseHash + pixelShader->auxHash;

	stateHash = std::rotl<uint64>(stateHash, 13);

	uint32 polygonCtrl = lcr.PA_SU_SC_MODE_CNTL.getRawValue();
	stateHash += polygonCtrl;
	stateHash = std::rotl<uint64>(stateHash, 7);

	stateHash += ctxRegister[Latte::REGADDR::PA_CL_CLIP_CNTL];
	stateHash = std::rotl<uint64>(stateHash, 7);

	const auto colorControlReg = ctxRegister[Latte::REGADDR::CB_COLOR_CONTROL];
	stateHash += colorControlReg;

	stateHash += ctxRegister[Latte::REGADDR::CB_TARGET_MASK];

	const uint32 blendEnableMask = (colorControlReg >> 8) & 0xFF;
	if (blendEnableMask)
	{
		for (auto i = 0; i < 8; ++i)
		{
			if (((blendEnableMask & (1 << i))) == 0)
				continue;
			stateHash = std::rotl<uint64>(stateHash, 7);
			stateHash += ctxRegister[Latte::REGADDR::CB_BLEND0_CONTROL + i];
		}
	}

	stateHash += renderPassObj->m_hashForPipeline;

	uint32 depthControl = ctxRegister[Latte::REGADDR::DB_DEPTH_CONTROL];
	bool stencilTestEnable = depthControl & 1;
	if (stencilTestEnable)
	{
		stateHash += ctxRegister[mmDB_STENCILREFMASK];
		stateHash = std::rotl<uint64>(stateHash, 17);
		if(depthControl & (1<<7)) // back stencil enable
		{
			stateHash += ctxRegister[mmDB_STENCILREFMASK_BF];
			stateHash = std::rotl<uint64>(stateHash, 13);
		}
	}
	else
	{
		// zero out stencil related bits (8-31)
		depthControl &= 0xFF;
	}

	stateHash = std::rotl<uint64>(stateHash, 17);
	stateHash += depthControl;

	// polygon offset
	if (polygonCtrl & (1 << 11))
	{
		// front offset enabled
		stateHash += 0x1111;
	}

	return stateHash;
}

void VulkanRenderer::draw_debugPipelineHashState()
{
	cemu_assert_debug(false);
}

PipelineInfo* VulkanRenderer::draw_getCachedPipeline()
{
	// todo - optimize m_pipeline_info_cache away and store directly in vk vertex shader
	const auto fetchShader = LatteSHRC_GetActiveFetchShader();
	const auto vertexShader = LatteSHRC_GetActiveVertexShader();
	const auto it = m_pipeline_info_cache.find(vertexShader->baseHash);
	if (it == m_pipeline_info_cache.cend())
		return nullptr;

	const auto geometryShader = LatteSHRC_GetActiveGeometryShader();
	const auto pixelShader = LatteSHRC_GetActivePixelShader();
	auto cachedFboVk = (CachedFBOVk*)m_state.activeFBO;

	const uint64 stateHash = draw_calculateGraphicsPipelineHash(fetchShader, vertexShader, geometryShader, pixelShader, cachedFboVk->GetRenderPassObj(), LatteGPUState.contextNew);

	const auto innerit = it->second.find(stateHash);
	if (innerit == it->second.cend())
		return nullptr;

	return innerit->second;
}

void VulkanRenderer::unregisterGraphicsPipeline(PipelineInfo* pipelineInfo)
{
	bool removedFromCache = false;
	for (auto& topMapItr : m_pipeline_info_cache)
	{
		auto& subMap = topMapItr.second;
		for (auto it = subMap.cbegin(); it != subMap.cend();)
		{
			if (it->second == pipelineInfo)
			{
				subMap.erase(it);
				removedFromCache = true;
				break;
			}
			++it;
		}
		if (removedFromCache)
			break;
	}
}

// make a guess if a pipeline is not essential
// non-essential means that skipping these drawcalls shouldn't lead to permanently corrupted graphics
bool VulkanRenderer::IsAsyncPipelineAllowed(uint32 numIndices)
{
	// frame debuggers dont handle async well (as of 2020)
	if (IsTracingToolEnabled())
		return false;

	CachedFBOVk* currentFBO = m_state.activeFBO;
	auto fboExtend = currentFBO->GetExtend();

	if (fboExtend.width == 1600 && fboExtend.height == 1600)
		return false; // Splatoon ink mechanics use 1600x1600 R8 and R8G8 framebuffers, this resolution is rare enough that we can just blacklist it globally

	if (currentFBO->hasDepthBuffer())
		return true; // aggressive filter but seems to work well so far

	// small index count (3,4,5,6) is often associated with full-viewport quads (which are considered essential due to often being used to generate persistent textures)
	if (numIndices <= 6)
	{

		return false;
	}

	return true;
}

// create graphics pipeline for current state
PipelineInfo* VulkanRenderer::draw_createGraphicsPipeline(uint32 indexCount)
{
	const auto fetchShader = LatteSHRC_GetActiveFetchShader();
	const auto vertexShader = LatteSHRC_GetActiveVertexShader();
	const auto geometryShader = LatteSHRC_GetActiveGeometryShader();
	const auto pixelShader = LatteSHRC_GetActivePixelShader();
	auto cachedFboVk = (CachedFBOVk*)m_state.activeFBO;

	uint64 minimalStateHash = draw_calculateMinimalGraphicsPipelineHash(fetchShader, LatteGPUState.contextNew);
	uint64 pipelineHash = draw_calculateGraphicsPipelineHash(fetchShader, vertexShader, geometryShader, pixelShader, cachedFboVk->GetRenderPassObj(), LatteGPUState.contextNew);

	// create PipelineInfo
	auto vkFBO = (CachedFBOVk*)(VulkanRenderer::GetInstance()->m_state.activeFBO);
	PipelineInfo* pipelineInfo = new PipelineInfo(minimalStateHash, pipelineHash, fetchShader, vertexShader, pixelShader, geometryShader);

	// register pipeline
	uint64 vsBaseHash = vertexShader->baseHash;
	auto it = m_pipeline_info_cache.emplace(vsBaseHash, robin_hood::unordered_flat_map<uint64, PipelineInfo*>());
	auto& cache_map = it.first->second;
	cache_map.emplace(pipelineHash, pipelineInfo);

	// init pipeline compiler
	PipelineCompiler* pipelineCompiler = new PipelineCompiler();

	bool requiresRobustBufferAccess = PipelineCompiler::CalcRobustBufferAccessRequirement(vertexShader, pixelShader, geometryShader);
	pipelineCompiler->InitFromCurrentGPUState(pipelineInfo, LatteGPUState.contextNew, vkFBO->GetRenderPassObj(), requiresRobustBufferAccess);
	pipelineCompiler->TrackAsCached(vsBaseHash, pipelineHash);

	// use heuristics based on parameter patterns to determine if the current drawcall is essential (non-skipable)
	bool allowAsyncCompile = false;
	if (GetConfig().async_compile)
		allowAsyncCompile = IsAsyncPipelineAllowed(indexCount);

	if (allowAsyncCompile)
	{
		// even when async is allowed, attempt synchronous creation first (which will immediately fail if the pipeline is not cached)
		if (pipelineCompiler->Compile(false, true, true) == false)
		{
			// shaders or pipeline not cached -> asynchronous compilation
			PipelineCompiler::CompileThreadPool_QueueCompilation(pipelineCompiler);
		}
		else
		{
			delete pipelineCompiler;
		}
	}
	else
	{
		// synchronous compilation
		pipelineCompiler->Compile(true, true, true);
		delete pipelineCompiler;
	}

	return pipelineInfo;
}

PipelineInfo* VulkanRenderer::draw_getOrCreateGraphicsPipeline(uint32 indexCount)
{
	auto cache_object = draw_getCachedPipeline();
	if (cache_object != nullptr)
	{

#ifdef CEMU_DEBUG_ASSERT
		cemu_assert_debug(cache_object->vertexShader == LatteSHRC_GetActiveVertexShader());
		cemu_assert_debug(cache_object->geometryShader == LatteSHRC_GetActiveGeometryShader());
		cemu_assert_debug(cache_object->pixelShader == LatteSHRC_GetActivePixelShader());
		if (cache_object->fetchShader->key != LatteSHRC_GetActiveFetchShader()->key ||
			cache_object->fetchShader->vkPipelineHashFragment != LatteSHRC_GetActiveFetchShader()->vkPipelineHashFragment)
		{
			debug_printf("Incompatible fetch shader %p %p\n", cache_object->fetchShader, LatteSHRC_GetActiveFetchShader());
			assert_dbg();
		}
		uint64 calcMinimalHash = draw_calculateMinimalGraphicsPipelineHash(LatteSHRC_GetActiveFetchShader(), LatteGPUState.contextNew);
		auto currentPrimitiveMode = LatteGPUState.contextNew.VGT_PRIMITIVE_TYPE.get_PRIMITIVE_MODE();
		cemu_assert_debug(cache_object->primitiveMode == currentPrimitiveMode);
		cemu_assert_debug(cache_object->minimalStateHash == calcMinimalHash);
#endif
		return cache_object;
	}
	//draw_debugPipelineHashState();

	return draw_createGraphicsPipeline(indexCount);
}

Renderer::IndexAllocation VulkanRenderer::indexData_reserveIndexMemory(uint32 size)
{
	VKRSynchronizedHeapAllocator::AllocatorReservation* resv = memoryManager->GetIndexAllocator().AllocateBufferMemory(size, 32);
	return { resv->memPtr, resv };
}

void VulkanRenderer::indexData_releaseIndexMemory(IndexAllocation& allocation)
{
	memoryManager->GetIndexAllocator().FreeReservation((VKRSynchronizedHeapAllocator::AllocatorReservation*)allocation.rendererInternal);
}

void VulkanRenderer::indexData_uploadIndexMemory(IndexAllocation& allocation)
{
	memoryManager->GetIndexAllocator().FlushReservation((VKRSynchronizedHeapAllocator::AllocatorReservation*)allocation.rendererInternal);
}

float s_vkUniformData[512 * 4];

uint32 VulkanRenderer::uniformData_uploadUniformDataBufferGetOffset(std::span<uint8> data)
{
	const uint32 bufferAlignmentM1 = std::max(m_featureControl.limits.minUniformBufferOffsetAlignment, m_featureControl.limits.nonCoherentAtomSize) - 1;
	const uint32 uniformSize = ((uint32)data.size() + bufferAlignmentM1) & ~bufferAlignmentM1;

	auto waitWhileCondition = [&](std::function<bool()> condition) {
		while (condition())
		{
			if (m_commandBufferSyncIndex == m_commandBufferIndex)
			{
				if (m_cmdBufferUniformRingbufIndices[m_commandBufferIndex] != m_uniformVarBufferReadIndex)
				{
					draw_endRenderPass();
					SubmitCommandBuffer();
				}
				else
				{
					// submitting work would not change readIndex, so there's no way for conditions based on it to change
					cemuLog_log(LogType::Force, "draw call overflowed and corrupted uniform ringbuffer. expect visual corruption");
					cemu_assert_suspicious();
					break;
				}
			}
			WaitForNextFinishedCommandBuffer();
		}
	};

	// wrap around if it doesnt fit consecutively
	if (m_uniformVarBufferWriteIndex + uniformSize > UNIFORMVAR_RINGBUFFER_SIZE)
	{
		waitWhileCondition([&]() {
			return m_uniformVarBufferReadIndex > m_uniformVarBufferWriteIndex || m_uniformVarBufferReadIndex == 0;
		});
		m_uniformVarBufferWriteIndex = 0;
	}

	auto ringBufRemaining = [&]() {
		ssize_t ringBufferUsedBytes = (ssize_t)m_uniformVarBufferWriteIndex - m_uniformVarBufferReadIndex;
		if (ringBufferUsedBytes < 0)
			ringBufferUsedBytes += UNIFORMVAR_RINGBUFFER_SIZE;
		return UNIFORMVAR_RINGBUFFER_SIZE - 1 - ringBufferUsedBytes;
	};
	waitWhileCondition([&]() {
		return ringBufRemaining() < uniformSize;
	});

	const uint32 uniformOffset = m_uniformVarBufferWriteIndex;
	memcpy(m_uniformVarBufferPtr + uniformOffset, data.data(), data.size());
	m_uniformVarBufferWriteIndex += uniformSize;
	// flush if not coherent
	if (!m_uniformVarBufferMemoryIsCoherent)
	{
		VkMappedMemoryRange flushedRange{};
		flushedRange.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
		flushedRange.memory = m_uniformVarBufferMemory;
		flushedRange.offset = uniformOffset;
		flushedRange.size = uniformSize;
		vkFlushMappedMemoryRanges(m_logicalDevice, 1, &flushedRange);
	}
	return uniformOffset;
}

void VulkanRenderer::uniformData_updateUniformVars(uint32 shaderStageIndex, LatteDecompilerShader* shader)
{
	auto GET_UNIFORM_DATA_PTR = [](size_t index) { return s_vkUniformData + (index / 4); };

	sint32 shaderAluConst;

	switch (shader->shaderType)
	{
	case LatteConst::ShaderType::Vertex:
		shaderAluConst = 0x400;
		break;
	case LatteConst::ShaderType::Pixel:
		shaderAluConst = 0;
		break;
	case LatteConst::ShaderType::Geometry:
		shaderAluConst = 0; // geometry shader has no ALU const
		break;
	default:
		UNREACHABLE;
	}

	if (shader->resourceMapping.uniformVarsBufferBindingPoint >= 0)
	{
		if (shader->uniform.list_ufTexRescale.empty() == false)
		{
			for (auto& entry : shader->uniform.list_ufTexRescale)
			{
				float* xyScale = LatteTexture_getEffectiveTextureScale(shader->shaderType, entry.texUnit);
				memcpy(entry.currentValue, xyScale, sizeof(float) * 2);
				memcpy(GET_UNIFORM_DATA_PTR(entry.uniformLocation), xyScale, sizeof(float) * 2);
			}
		}
		if (shader->uniform.loc_alphaTestRef >= 0)
		{
			*GET_UNIFORM_DATA_PTR(shader->uniform.loc_alphaTestRef) = LatteGPUState.contextNew.SX_ALPHA_REF.get_ALPHA_TEST_REF();
		}
		if (shader->uniform.loc_pointSize >= 0)
		{
			const auto& pointSizeReg = LatteGPUState.contextNew.PA_SU_POINT_SIZE;
			float pointWidth = (float)pointSizeReg.get_WIDTH() / 8.0f;
			if (pointWidth == 0.0f)
				pointWidth = 1.0f / 8.0f; // minimum size
			*GET_UNIFORM_DATA_PTR(shader->uniform.loc_pointSize) = pointWidth;
		}
		if (shader->uniform.loc_remapped >= 0)
		{
			LatteBufferCache_LoadRemappedUniforms(shader, GET_UNIFORM_DATA_PTR(shader->uniform.loc_remapped));
		}
		if (shader->uniform.loc_uniformRegister >= 0)
		{
			uint32* uniformRegData = (uint32*)(LatteGPUState.contextRegister + mmSQ_ALU_CONSTANT0_0 + shaderAluConst);
			memcpy(GET_UNIFORM_DATA_PTR(shader->uniform.loc_uniformRegister), uniformRegData, shader->uniform.count_uniformRegister * 16);
		}
		if (shader->uniform.loc_windowSpaceToClipSpaceTransform >= 0)
		{
			sint32 viewportWidth;
			sint32 viewportHeight;
			LatteRenderTarget_GetCurrentVirtualViewportSize(&viewportWidth, &viewportHeight); // always call after _updateViewport()
			float* v = GET_UNIFORM_DATA_PTR(shader->uniform.loc_windowSpaceToClipSpaceTransform);
			v[0] = 2.0f / (float)viewportWidth;
			v[1] = 2.0f / (float)viewportHeight;
		}
		if (shader->uniform.loc_fragCoordScale >= 0)
		{
			LatteMRT::GetCurrentFragCoordScale(GET_UNIFORM_DATA_PTR(shader->uniform.loc_fragCoordScale));
		}
		if (shader->uniform.loc_verticesPerInstance >= 0)
		{
			*(int*)GET_UNIFORM_DATA_PTR(shader->uniform.loc_verticesPerInstance) = m_streamoutState.verticesPerInstance;
			for (sint32 b = 0; b < LATTE_NUM_STREAMOUT_BUFFER; b++)
			{
				if (shader->uniform.loc_streamoutBufferBase[b] >= 0)
				{
					*(uint32*)GET_UNIFORM_DATA_PTR(shader->uniform.loc_streamoutBufferBase[b]) = m_streamoutState.buffer[b].ringBufferOffset;
				}
			}
		}
		dynamicOffsetInfo.uniformVarBufferOffset[shaderStageIndex] = uniformData_uploadUniformDataBufferGetOffset({(uint8*)s_vkUniformData, shader->uniform.uniformRangeSize});
	}
}

void VulkanRenderer::draw_prepareDynamicOffsetsForDescriptorSet(uint32 shaderStageIndex, uint32* dynamicOffsets,
	sint32& numDynOffsets,
	const PipelineInfo* pipeline_info)
{
	numDynOffsets = 0;
	if (pipeline_info->dynamicOffsetInfo.hasUniformVar[shaderStageIndex])
	{
		dynamicOffsets[0] = dynamicOffsetInfo.uniformVarBufferOffset[shaderStageIndex];
		numDynOffsets++;
	}
	if (pipeline_info->dynamicOffsetInfo.hasUniformBuffers[shaderStageIndex])
	{
		for (auto& itr : pipeline_info->dynamicOffsetInfo.list_uniformBuffers[shaderStageIndex])
		{
			dynamicOffsets[numDynOffsets] = dynamicOffsetInfo.shaderUB[shaderStageIndex].uniformBufferOffset[itr];
			numDynOffsets++;
		}
	}
}

uint64 VulkanRenderer::GetDescriptorSetStateHash(LatteDecompilerShader* shader)
{
	uint64 hash = 0;

	const sint32 textureCount = shader->resourceMapping.getTextureCount();
	for (int i = 0; i < textureCount; ++i)
	{
		const auto relative_textureUnit = shader->resourceMapping.getTextureUnitFromBindingPoint(i);
		auto hostTextureUnit = relative_textureUnit;
		auto textureDim = shader->textureUnitDim[relative_textureUnit];
		auto texUnitRegIndex = hostTextureUnit * 7;
		switch (shader->shaderType)
		{
		case LatteConst::ShaderType::Vertex:
			hostTextureUnit += LATTE_CEMU_VS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS;
			break;
		case LatteConst::ShaderType::Pixel:
			hostTextureUnit += LATTE_CEMU_PS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS;
			break;
		case LatteConst::ShaderType::Geometry:
			hostTextureUnit += LATTE_CEMU_GS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_GS;
			break;
		default:
			UNREACHABLE;
		}

		auto texture = m_state.boundTexture[hostTextureUnit];
		if (!texture)
			continue;

		const uint32 word4 = LatteGPUState.contextRegister[texUnitRegIndex + 4];

		uint32 samplerIndex = shader->textureUnitSamplerAssignment[relative_textureUnit];
		if (samplerIndex != LATTE_DECOMPILER_SAMPLER_NONE)
		{
			samplerIndex += LatteDecompiler_getTextureSamplerBaseIndex(shader->shaderType);
			hash += LatteGPUState.contextRegister[Latte::REGADDR::SQ_TEX_SAMPLER_WORD0_0 + samplerIndex * 3 + 0];
			hash = std::rotl<uint64>(hash, 7);
			hash += LatteGPUState.contextRegister[Latte::REGADDR::SQ_TEX_SAMPLER_WORD0_0 + samplerIndex * 3 + 1];
			hash = std::rotl<uint64>(hash, 7);
			hash += LatteGPUState.contextRegister[Latte::REGADDR::SQ_TEX_SAMPLER_WORD0_0 + samplerIndex * 3 + 2];
			hash = std::rotl<uint64>(hash, 7);
		}
		hash = std::rotl<uint64>(hash, 7);
		// hash view id + swizzle mask
		hash += (uint64)texture->GetUniqueId();
		hash = std::rotr<uint64>(hash, 21);
		hash += (uint64)(word4 & 0x0FFF0000);
	}

	return hash;
}

VkDescriptorSetInfo* VulkanRenderer::draw_getOrCreateDescriptorSet(PipelineInfo* pipeline_info, LatteDecompilerShader* shader)
{
	const uint64 stateHash = GetDescriptorSetStateHash(shader);

	VkDescriptorSetLayout descriptor_set_layout;
	switch (shader->shaderType)
	{
	case LatteConst::ShaderType::Vertex:
	{
		const auto it = pipeline_info->vertex_ds_cache.find(stateHash);
		if (it != pipeline_info->vertex_ds_cache.cend())
			return it->second;
		descriptor_set_layout = pipeline_info->m_vkrObjPipeline->m_vertexDSL;
		break;
	}
	case LatteConst::ShaderType::Pixel:
	{
		const auto it = pipeline_info->pixel_ds_cache.find(stateHash);
		if (it != pipeline_info->pixel_ds_cache.cend())
			return it->second;
		descriptor_set_layout = pipeline_info->m_vkrObjPipeline->m_pixelDSL;
		break;
	}
	case LatteConst::ShaderType::Geometry:
	{
		const auto it = pipeline_info->geometry_ds_cache.find(stateHash);
		if (it != pipeline_info->geometry_ds_cache.cend())
			return it->second;
		descriptor_set_layout = pipeline_info->m_vkrObjPipeline->m_geometryDSL;
		break;
	}
	default:
		UNREACHABLE;
	}

	// create new descriptor set
	VkDescriptorSetInfo* dsInfo = new VkDescriptorSetInfo();
	dsInfo->stateHash = stateHash;
	dsInfo->shaderType = shader->shaderType;
	dsInfo->pipeline_info = pipeline_info;

	dsInfo->m_vkObjDescriptorSet = new VKRObjectDescriptorSet();
	auto vkObjDS = dsInfo->m_vkObjDescriptorSet;

	VkDescriptorSetAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	allocInfo.descriptorPool = m_descriptorPool;
	allocInfo.descriptorSetCount = 1;
	allocInfo.pSetLayouts = &descriptor_set_layout;

	VkDescriptorSet result;
	if (vkAllocateDescriptorSets(m_logicalDevice, &allocInfo, &result) != VK_SUCCESS)
	{
		UnrecoverableError(fmt::format("Failed to allocate descriptor sets. Currently allocated: Descriptors={} TextureSamplers={} DynUniformBuffers={} StorageBuffers={}",
			performanceMonitor.vk.numDescriptorSets.get(),
			performanceMonitor.vk.numDescriptorSamplerTextures.get(),
			performanceMonitor.vk.numDescriptorDynUniformBuffers.get(),
			performanceMonitor.vk.numDescriptorStorageBuffers.get()
		).c_str());
	}
	vkObjDS->descriptorSet = result;

	sint32 textureCount = shader->resourceMapping.getTextureCount();

	std::vector<VkWriteDescriptorSet> descriptorWrites;
	std::vector<VkDescriptorImageInfo> textureArray;
	for (int i = 0; i < textureCount; ++i)
	{
		VkDescriptorImageInfo info{};
		const auto relative_textureUnit = shader->resourceMapping.getTextureUnitFromBindingPoint(i);
		auto hostTextureUnit = relative_textureUnit;
		auto textureDim = shader->textureUnitDim[relative_textureUnit];
		auto texUnitRegIndex = hostTextureUnit * 7;
		switch (shader->shaderType)
		{
		case LatteConst::ShaderType::Vertex:
			hostTextureUnit += LATTE_CEMU_VS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS;
			break;
		case LatteConst::ShaderType::Pixel:
			hostTextureUnit += LATTE_CEMU_PS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS;
			break;
		case LatteConst::ShaderType::Geometry:
			hostTextureUnit += LATTE_CEMU_GS_TEX_UNIT_BASE;
			texUnitRegIndex += Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_GS;
			break;
		default:
			UNREACHABLE;
		}

		auto textureView = m_state.boundTexture[hostTextureUnit];
		if (!textureView)
		{
			if (textureDim == Latte::E_DIM::DIM_1D)
			{
				info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
				info.imageView = nullTexture1D.view;
				info.sampler = nullTexture1D.sampler;
				textureArray.emplace_back(info);
			}
			else
			{
				info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
				info.imageView = nullTexture2D.view;
				info.sampler = nullTexture2D.sampler;
				textureArray.emplace_back(info);
			}
			continue;
		}
		// safeguard to avoid using mismatching texture dimensions
		// if we properly support aux hash for vs/gs this should never trigger
		if (textureDim == Latte::E_DIM::DIM_1D && (textureView->dim != Latte::E_DIM::DIM_1D))
		{
			// should be 1D
			info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
			info.imageView = nullTexture1D.view;
			info.sampler = nullTexture1D.sampler;
			textureArray.emplace_back(info);
			// cemuLog_log(LogType::Force, "Vulkan-Info: Shader 0x{:016x} uses 1D texture but bound texture has mismatching type (dim: 0x{:02x})", shader->baseHash, textureView->gx2Dim);
			continue;
		}
		else if (textureDim == Latte::E_DIM::DIM_2D && (textureView->dim != Latte::E_DIM::DIM_2D && textureView->dim != Latte::E_DIM::DIM_2D_MSAA))
		{
			// should be 2D
			// is GPU7 fine with 2D access to a 2D_ARRAY texture?
			info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
			info.imageView = nullTexture2D.view;
			info.sampler = nullTexture2D.sampler;
			textureArray.emplace_back(info);
			// cemuLog_log(LogType::Force, "Vulkan-Info: Shader 0x{:016x} uses 2D texture but bound texture has mismatching type (dim: 0x{:02x})", shader->baseHash, textureView->gx2Dim);
			continue;
		}

		info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

		VkSamplerCustomBorderColorCreateInfoEXT samplerCustomBorderColor{};

		VkSamplerCreateInfo samplerInfo{};
		samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;

		LatteTexture* baseTexture = textureView->baseTexture;
		// get texture register word 0
		uint32 word4 = LatteGPUState.contextRegister[texUnitRegIndex + 4];

		auto imageViewObj = textureView->GetSamplerView(word4);
		info.imageView = imageViewObj->m_textureImageView;
		vkObjDS->addRef(imageViewObj);

		// track relation between view and descriptor set
		vectorAppendUnique(dsInfo->list_referencedViews, textureView);
		textureView->AddDescriptorSetReference(dsInfo);

		if (!baseTexture->IsCompressedFormat())
			vectorAppendUnique(dsInfo->list_fboCandidates, (LatteTextureVk*)baseTexture);

		uint32 stageSamplerIndex = shader->textureUnitSamplerAssignment[relative_textureUnit];
		if (stageSamplerIndex != LATTE_DECOMPILER_SAMPLER_NONE)
		{
			uint32 samplerIndex = stageSamplerIndex + LatteDecompiler_getTextureSamplerBaseIndex(shader->shaderType);
			const _LatteRegisterSetSampler* samplerWords = LatteGPUState.contextNew.SQ_TEX_SAMPLER + samplerIndex;

			// lod
			uint32 iMinLOD = samplerWords->WORD1.get_MIN_LOD();
			uint32 iMaxLOD = samplerWords->WORD1.get_MAX_LOD();
			sint32 iLodBias = samplerWords->WORD1.get_LOD_BIAS();

			// apply relative lod bias from graphic pack
			if (baseTexture->overwriteInfo.hasRelativeLodBias)
				iLodBias += baseTexture->overwriteInfo.relativeLodBias;
			// apply absolute lod bias from graphic pack
			if (baseTexture->overwriteInfo.hasLodBias)
				iLodBias = baseTexture->overwriteInfo.lodBias;

			auto filterMip = samplerWords->WORD0.get_MIP_FILTER();
			if (filterMip == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_Z_FILTER::NONE)
			{
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
				samplerInfo.minLod = 0;
				samplerInfo.maxLod = 0.25f;
			}
			else if (filterMip == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_Z_FILTER::POINT)
			{
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
				samplerInfo.minLod = (float)iMinLOD / 64.0f;
				samplerInfo.maxLod = (float)iMaxLOD / 64.0f;
			}
			else if (filterMip == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_Z_FILTER::LINEAR)
			{
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
				samplerInfo.minLod = (float)iMinLOD / 64.0f;
				samplerInfo.maxLod = (float)iMaxLOD / 64.0f;
			}
			else
			{
				// fallback for invalid constants
				samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
				samplerInfo.minLod = (float)iMinLOD / 64.0f;
				samplerInfo.maxLod = (float)iMaxLOD / 64.0f;
			}

			auto filterMin = samplerWords->WORD0.get_XY_MIN_FILTER();
			cemu_assert_debug(filterMin != Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::BICUBIC); // todo
			samplerInfo.minFilter = (filterMin == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::POINT || filterMin == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::ANISO_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;

			auto filterMag = samplerWords->WORD0.get_XY_MAG_FILTER();
			samplerInfo.magFilter = (filterMag == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::POINT || filterMin == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_XY_FILTER::ANISO_POINT) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;

			auto filterZ = samplerWords->WORD0.get_Z_FILTER();
			// todo: z-filter for texture array samplers is customizable for GPU7 but OpenGL/Vulkan doesn't expose this functionality?

			static const VkSamplerAddressMode s_vkClampTable[] = {
				VK_SAMPLER_ADDRESS_MODE_REPEAT, // WRAP
				VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, // MIRROR
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, // CLAMP_LAST_TEXEL
				VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE, // MIRROR_ONCE_LAST_TEXEL
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, // unsupported HALF_BORDER
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, // unsupported MIRROR_ONCE_HALF_BORDER
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, // CLAMP_BORDER
				VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER // MIRROR_ONCE_BORDER
			};

			auto clampX = samplerWords->WORD0.get_CLAMP_X();
			auto clampY = samplerWords->WORD0.get_CLAMP_Y();
			auto clampZ = samplerWords->WORD0.get_CLAMP_Z();

			samplerInfo.addressModeU = s_vkClampTable[(size_t)clampX];
			samplerInfo.addressModeV = s_vkClampTable[(size_t)clampY];
			samplerInfo.addressModeW = s_vkClampTable[(size_t)clampZ];

			auto maxAniso = samplerWords->WORD0.get_MAX_ANISO_RATIO();

			if (baseTexture->overwriteInfo.anisotropicLevel >= 0)
				maxAniso = baseTexture->overwriteInfo.anisotropicLevel;

			if (maxAniso > 0)
			{
				samplerInfo.anisotropyEnable = VK_TRUE;
				samplerInfo.maxAnisotropy = (float)(1 << maxAniso);
			}
			else
			{
				samplerInfo.anisotropyEnable = VK_FALSE;
				samplerInfo.maxAnisotropy = 1.0f;
			}

			samplerInfo.mipLodBias = (float)iLodBias / 64.0f;

			// depth compare
			uint8 depthCompareMode = shader->textureUsesDepthCompare[relative_textureUnit] ? 1 : 0;
			static const VkCompareOp s_vkCompareOps[]
			{
				VK_COMPARE_OP_NEVER,
				VK_COMPARE_OP_LESS,
				VK_COMPARE_OP_EQUAL,
				VK_COMPARE_OP_LESS_OR_EQUAL,
				VK_COMPARE_OP_GREATER,
				VK_COMPARE_OP_NOT_EQUAL,
				VK_COMPARE_OP_GREATER_OR_EQUAL,
				VK_COMPARE_OP_ALWAYS,
			};
			if (depthCompareMode == 1)
			{
				samplerInfo.compareEnable = VK_TRUE;
				samplerInfo.compareOp = s_vkCompareOps[(size_t)samplerWords->WORD0.get_DEPTH_COMPARE_FUNCTION()];
			}
			else
			{
				samplerInfo.compareEnable = VK_FALSE;
			}

			// border
			auto borderType = samplerWords->WORD0.get_BORDER_COLOR_TYPE();

			if (borderType == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_BORDER_COLOR_TYPE::TRANSPARENT_BLACK)
				samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
			else if (borderType == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_BORDER_COLOR_TYPE::OPAQUE_BLACK)
				samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
			else if (borderType == Latte::LATTE_SQ_TEX_SAMPLER_WORD0_0::E_BORDER_COLOR_TYPE::OPAQUE_WHITE)
				samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
			else
			{
				if (this->m_featureControl.deviceExtensions.custom_border_color_without_format)
				{
					samplerCustomBorderColor.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
					samplerCustomBorderColor.format = VK_FORMAT_UNDEFINED;

					_LatteRegisterSetSamplerBorderColor* borderColorReg;
					if (shader->shaderType == LatteConst::ShaderType::Vertex)
						borderColorReg = LatteGPUState.contextNew.TD_VS_SAMPLER_BORDER_COLOR + stageSamplerIndex;
					else if (shader->shaderType == LatteConst::ShaderType::Pixel)
						borderColorReg = LatteGPUState.contextNew.TD_PS_SAMPLER_BORDER_COLOR + stageSamplerIndex;
					else // geometry
						borderColorReg = LatteGPUState.contextNew.TD_GS_SAMPLER_BORDER_COLOR + stageSamplerIndex;
					samplerCustomBorderColor.customBorderColor.float32[0] = borderColorReg->red.get_channelValue();
					samplerCustomBorderColor.customBorderColor.float32[1] = borderColorReg->green.get_channelValue();
					samplerCustomBorderColor.customBorderColor.float32[2] = borderColorReg->blue.get_channelValue();
					samplerCustomBorderColor.customBorderColor.float32[3] = borderColorReg->alpha.get_channelValue();

					samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
					samplerInfo.pNext = &samplerCustomBorderColor;
				}
				else
				{
					// default to transparent black if custom border color is not supported
					samplerInfo.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
				}
			}
		}

		VKRObjectSampler* samplerObj = VKRObjectSampler::GetOrCreateSampler(&samplerInfo);
		vkObjDS->addRef(samplerObj);
		info.sampler = samplerObj->GetSampler();
		textureArray.emplace_back(info);
	}

	if (textureCount > 0)
	{
		for (sint32 i = 0; i < textureCount; i++)
		{
			VkWriteDescriptorSet write_descriptor{};
			write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			write_descriptor.dstSet = result;
			write_descriptor.dstBinding = shader->resourceMapping.getTextureBaseBindingPoint() + i;
			write_descriptor.dstArrayElement = 0;
			write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			write_descriptor.descriptorCount = 1;
			write_descriptor.pImageInfo = textureArray.data() + i;
			descriptorWrites.emplace_back(write_descriptor);
			performanceMonitor.vk.numDescriptorSamplerTextures.increment();
			dsInfo->statsNumSamplerTextures++;
		}
	}

	// descriptor for uniform vars (as buffer)

	VkDescriptorBufferInfo uniformVarsBufferInfo{};

	if (shader->resourceMapping.uniformVarsBufferBindingPoint >= 0)
	{
		uniformVarsBufferInfo.buffer = m_uniformVarBuffer;
		uniformVarsBufferInfo.offset = 0; // fixed offset is always zero since we only use dynamic offsets
		uniformVarsBufferInfo.range = shader->uniform.uniformRangeSize;

		VkWriteDescriptorSet write_descriptor{};
		write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write_descriptor.dstSet = result;
		write_descriptor.dstBinding = shader->resourceMapping.uniformVarsBufferBindingPoint;
		write_descriptor.dstArrayElement = 0;
		write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		write_descriptor.descriptorCount = 1;
		write_descriptor.pBufferInfo = &uniformVarsBufferInfo;
		descriptorWrites.emplace_back(write_descriptor);
		performanceMonitor.vk.numDescriptorDynUniformBuffers.increment();
		dsInfo->statsNumDynUniformBuffers++;
	}

	// descriptor for uniform buffers

	VkDescriptorBufferInfo uniformBufferInfo{};
	uniformBufferInfo.buffer = m_useHostMemoryForCache ? m_importedMem : m_bufferCache;
	uniformBufferInfo.offset = 0; // fixed offset is always zero since we only use dynamic offsets

	if (m_vendor == GfxVendor::AMD)
	{
		// on AMD we enable robust buffer access and map the remaining range of the buffer
		uniformBufferInfo.range = VK_WHOLE_SIZE;
	}
	else
	{
		// on other vendors (which may not allow large range values) we disable robust buffer access and use a fixed size
		// update: starting with their Vulkan 1.2 drivers Nvidia now also prevents out-of-bounds access. Unlike on AMD, we can't use VK_WHOLE_SIZE due to 64KB size limit of uniforms
		// as a workaround we set the size to the allowed maximum. A proper solution would be to use SSBOs for large uniforms / uniforms with unknown size?
		uniformBufferInfo.range = 1024 * 16 * 4; // XCX
	}

	for (sint32 i = 0; i < LATTE_NUM_MAX_UNIFORM_BUFFERS; i++)
	{
		if (shader->resourceMapping.uniformBuffersBindingPoint[i] >= 0)
		{
			VkWriteDescriptorSet write_descriptor{};
			write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			write_descriptor.dstSet = result;
			write_descriptor.dstBinding = shader->resourceMapping.uniformBuffersBindingPoint[i];
			write_descriptor.dstArrayElement = 0;
			write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
			write_descriptor.descriptorCount = 1;
			write_descriptor.pBufferInfo = &uniformBufferInfo;
			descriptorWrites.emplace_back(write_descriptor);
			performanceMonitor.vk.numDescriptorDynUniformBuffers.increment();
			dsInfo->statsNumDynUniformBuffers++;
		}
	}


	VkDescriptorBufferInfo tfStorageBufferInfo{};

	if (shader->resourceMapping.tfStorageBindingPoint >= 0)
	{
		tfStorageBufferInfo.buffer = m_xfbRingBuffer;
		tfStorageBufferInfo.offset = 0; // offset is calculated in shader
		tfStorageBufferInfo.range = VK_WHOLE_SIZE;

		VkWriteDescriptorSet write_descriptor{};
		write_descriptor.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write_descriptor.dstSet = result;
		write_descriptor.dstBinding = shader->resourceMapping.tfStorageBindingPoint;
		write_descriptor.dstArrayElement = 0;
		write_descriptor.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		write_descriptor.descriptorCount = 1;
		write_descriptor.pBufferInfo = &tfStorageBufferInfo;
		descriptorWrites.emplace_back(write_descriptor);
		performanceMonitor.vk.numDescriptorStorageBuffers.increment();
		dsInfo->statsNumStorageBuffers++;
	}

	if (!descriptorWrites.empty())
		vkUpdateDescriptorSets(m_logicalDevice, (uint32)descriptorWrites.size(), descriptorWrites.data(), 0, nullptr);

	switch (shader->shaderType)
	{
	case LatteConst::ShaderType::Vertex:
	{
		pipeline_info->vertex_ds_cache[stateHash] = dsInfo;
		break;
	}
	case LatteConst::ShaderType::Pixel:
	{
		pipeline_info->pixel_ds_cache[stateHash] = dsInfo;
		break;
	}
	case LatteConst::ShaderType::Geometry:
	{
		pipeline_info->geometry_ds_cache[stateHash] = dsInfo;
		break;
	}
	default:
		UNREACHABLE;
	}

	return dsInfo;
}

void VulkanRenderer::sync_inputTexturesChanged()
{
	bool writeFlushRequired = false;
	bool vertexStageNeeded = false; // a vertex/geometry shader samples a texture that was just rendered to

	if (m_state.activeVertexDS)
	{
		for (auto& tex : m_state.activeVertexDS->list_fboCandidates)
		{
			tex->m_vkFlushIndex_read = m_state.currentFlushIndex;
			if (tex->m_vkFlushIndex_write == m_state.currentFlushIndex)
			{
				writeFlushRequired = true;
				vertexStageNeeded = true;
			}
		}
	}
	if (m_state.activeGeometryDS)
	{
		for (auto& tex : m_state.activeGeometryDS->list_fboCandidates)
		{
			tex->m_vkFlushIndex_read = m_state.currentFlushIndex;
			if (tex->m_vkFlushIndex_write == m_state.currentFlushIndex)
			{
				writeFlushRequired = true;
				vertexStageNeeded = true;
			}
		}
	}
	if (m_state.activePixelDS)
	{
		for (auto& tex : m_state.activePixelDS->list_fboCandidates)
		{
			tex->m_vkFlushIndex_read = m_state.currentFlushIndex;
			if (tex->m_vkFlushIndex_write == m_state.currentFlushIndex)
				writeFlushRequired = true;
		}
	}
	// barrier here
	if (writeFlushRequired)
	{
		VkMemoryBarrier memoryBarrier{};
		memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		memoryBarrier.srcAccessMask = 0;
		memoryBarrier.dstAccessMask = 0;

		VkPipelineStageFlags srcStage = 0;
		VkPipelineStageFlags dstStage = 0;

		// src
		srcStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		memoryBarrier.srcAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		srcStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		memoryBarrier.srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

		// dst
		dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		memoryBarrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

		dstStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		memoryBarrier.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

		// Tile based GPUs run the vertex work of the next pass while the fragment work of the previous pass is still running.
		// A barrier that makes the vertex stage wait removes that overlap, so only do that when a vertex shader really reads the result.
		if (GetConfig().vk_narrow_barriers && !vertexStageNeeded)
			dstStage &= ~(VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT);

		vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStage, dstStage, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);

		performanceMonitor.vk.numDrawBarriersPerFrame.increment();
		ClaudeDiag::drawBarriers++;
		ClaudeDiag::NoteBarrier();

		m_state.currentFlushIndex++;
	}
}

void VulkanRenderer::sync_RenderPassLoadTextures(CachedFBOVk* fboVk)
{
	const bool vertexStageNeeded = false;
	bool readFlushRequired = false;
	// always called after draw_inputTexturesChanged()
	for (auto& tex : fboVk->GetTextures())
	{
		LatteTextureVk* texVk = (LatteTextureVk*)tex;
		// write-before-write
		if (texVk->m_vkFlushIndex_write == m_state.currentFlushIndex)
			readFlushRequired = true;


		texVk->m_vkFlushIndex_write = m_state.currentFlushIndex;
		// todo - also check for write-before-write ?
		if (texVk->m_vkFlushIndex_read == m_state.currentFlushIndex)
			readFlushRequired = true;
	}
	// barrier here
	if (readFlushRequired)
	{
		VkMemoryBarrier memoryBarrier{};
		memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		memoryBarrier.srcAccessMask = 0;
		memoryBarrier.dstAccessMask = 0;

		VkPipelineStageFlags srcStage = 0;
		VkPipelineStageFlags dstStage = 0;

		// src
		srcStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		memoryBarrier.srcAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		srcStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		memoryBarrier.srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

		// dst
		dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		memoryBarrier.dstAccessMask |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

		dstStage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		memoryBarrier.dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

		// Tile based GPUs run the vertex work of the next pass while the fragment work of the previous pass is still running.
		// A barrier that makes the vertex stage wait removes that overlap, so only do that when a vertex shader really reads the result.
		if (GetConfig().vk_narrow_barriers && !vertexStageNeeded)
			dstStage &= ~(VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT);

		vkCmdPipelineBarrier(m_state.currentCommandBuffer, srcStage, dstStage, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);

		performanceMonitor.vk.numDrawBarriersPerFrame.increment();
		ClaudeDiag::drawBarriers++;
		ClaudeDiag::NoteBarrier();

		m_state.currentFlushIndex++;
	}
}

void VulkanRenderer::sync_RenderPassStoreTextures(CachedFBOVk* fboVk)
{
	uint32 flushIndex = m_state.currentFlushIndex;
	for (auto& tex : fboVk->GetTextures())
	{
		LatteTextureVk* texVk = (LatteTextureVk*)tex;
		texVk->m_vkFlushIndex_write = flushIndex;
	}
}

void VulkanRenderer::draw_prepareDescriptorSets(PipelineInfo* pipeline_info, VkDescriptorSetInfo*& vertexDS, VkDescriptorSetInfo*& pixelDS, VkDescriptorSetInfo*& geometryDS)
{
	const auto vertexShader = LatteSHRC_GetActiveVertexShader();
	const auto geometryShader = LatteSHRC_GetActiveGeometryShader();
	const auto pixelShader = LatteSHRC_GetActivePixelShader();

	auto prepareShaderDescriptors = [this, &pipeline_info](LatteDecompilerShader* shader) -> VkDescriptorSetInfo* {
		if (!shader)
			return nullptr;
		auto descriptorSetInfo = draw_getOrCreateDescriptorSet(pipeline_info, shader);
		descriptorSetInfo->m_vkObjDescriptorSet->flagForCurrentCommandBuffer();
		return descriptorSetInfo;
	};

	vertexDS = prepareShaderDescriptors(vertexShader);
	pixelDS = prepareShaderDescriptors(pixelShader);
	geometryDS = prepareShaderDescriptors(geometryShader);
}

void VulkanRenderer::draw_updateVkBlendConstants()
{
	uint32* blendColorConstant = LatteGPUState.contextRegister + Latte::REGADDR::CB_BLEND_RED;
	vkCmdSetBlendConstants(m_state.currentCommandBuffer, (const float*)blendColorConstant);
}

void VulkanRenderer::draw_updateDepthBias(bool forceUpdate)
{
	uint32 frontScaleU32 = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_SCALE.getRawValue();
	uint32 frontOffsetU32 = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_OFFSET.getRawValue();
	uint32 offsetClampU32 = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_CLAMP.getRawValue();

	if (forceUpdate == false &&
		m_state.prevPolygonFrontScaleU32 == frontScaleU32 &&
		m_state.prevPolygonFrontOffsetU32 == frontOffsetU32 &&
		m_state.prevPolygonFrontClampU32 == offsetClampU32)
		return;

	m_state.prevPolygonFrontScaleU32 = frontScaleU32;
	m_state.prevPolygonFrontOffsetU32 = frontOffsetU32;
	m_state.prevPolygonFrontClampU32 = offsetClampU32;

	float frontScale = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_SCALE.get_SCALE();
	float frontOffset = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_FRONT_OFFSET.get_OFFSET();
	float offsetClamp = LatteGPUState.contextNew.PA_SU_POLY_OFFSET_CLAMP.get_CLAMP();

	frontScale /= 16.0f;

	vkCmdSetDepthBias(m_state.currentCommandBuffer, frontOffset, offsetClamp, frontScale);
}

bool s_syncOnNextDraw = false;

void VulkanRenderer::draw_setRenderPass()
{
	CachedFBOVk* fboVk = m_state.activeFBO;

	// update self-dependency flag
	if (m_state.descriptorSetsChanged || m_state.activeRenderpassFBO != fboVk)
	{
		m_state.hasRenderSelfDependency = fboVk->CheckForCollision(m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS);
	}

	auto vkObjRenderPass = fboVk->GetRenderPassObj();
	auto vkObjFramebuffer = fboVk->GetFramebufferObj();

	bool overridePassReuse = m_state.hasRenderSelfDependency && (GetConfig().vk_accurate_barriers || m_state.activePipelineInfo->neverSkipAccurateBarrier);

	if (!overridePassReuse && m_state.activeRenderpassFBO == fboVk)
	{
		if (m_state.descriptorSetsChanged)
			sync_inputTexturesChanged();
		return;
	}
	draw_endRenderPass();
	if (m_state.descriptorSetsChanged)
		sync_inputTexturesChanged();

	// assume that FBO changed, update self-dependency state
	m_state.hasRenderSelfDependency = fboVk->CheckForCollision(m_state.activeVertexDS, m_state.activeGeometryDS, m_state.activePixelDS);

	sync_RenderPassLoadTextures(fboVk);

	{
		const uint32 claudeBpp = (fboVk->colorBuffer[0].texture && fboVk->colorBuffer[0].texture->baseTexture) ? fboVk->colorBuffer[0].texture->baseTexture->GetBPP() : 0;
		gpuTs_passBegin(ClaudeDiag::MakeGroupKey(fboVk->GetExtend().width, fboVk->GetExtend().height, fboVk->calculateNumColorBuffers(), claudeBpp, fboVk->hasDepthBuffer()));
	}
	if (m_featureControl.deviceExtensions.dynamic_rendering)
	{
		vkCmdBeginRenderingKHR(m_state.currentCommandBuffer, fboVk->GetRenderingInfo());
	}
	else
	{
		VkRenderPass renderPass = vkObjRenderPass->m_renderPass;
		VkFramebuffer framebuffer = vkObjFramebuffer->m_frameBuffer;
		VkExtent2D extend = fboVk->GetExtend();

		VkRenderPassBeginInfo renderPassInfo{};
		renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		renderPassInfo.renderPass = renderPass;
		renderPassInfo.framebuffer = framebuffer;
		renderPassInfo.renderArea.offset = { 0, 0 };
		renderPassInfo.renderArea.extent = extend;
		renderPassInfo.clearValueCount = 0;
		vkCmdBeginRenderPass(m_state.currentCommandBuffer, &renderPassInfo, VK_SUBPASS_CONTENTS_INLINE);
	}

	m_state.activeRenderpassFBO = fboVk;

	vkObjRenderPass->flagForCurrentCommandBuffer();
	vkObjFramebuffer->flagForCurrentCommandBuffer();

	performanceMonitor.vk.numBeginRenderpassPerFrame.increment();
	ClaudeDiag::renderPassBegins++;
	ClaudeDiag::NotePassBegin(fboVk->GetExtend().width, fboVk->GetExtend().height, fboVk->calculateNumColorBuffers(),
		(fboVk->colorBuffer[0].texture && fboVk->colorBuffer[0].texture->baseTexture) ? fboVk->colorBuffer[0].texture->baseTexture->GetBPP() : 0, fboVk->hasDepthBuffer());
}

void VulkanRenderer::gpuTs_init()
{
	m_gpuTsState = -1;
	if (!ClaudeDiag::detailedLog)
		return;
	if (m_gpuTsPeriod <= 0.0f || m_indices.graphicsFamily < 0)
		return;
	uint32 familyCount = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &familyCount, nullptr);
	std::vector<VkQueueFamilyProperties> families(familyCount);
	vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &familyCount, families.data());
	if ((uint32)m_indices.graphicsFamily >= familyCount || families[m_indices.graphicsFamily].timestampValidBits < 32)
	{
		cemuLog_log(LogType::Force, "Vulkan: GPU timestamps not available on the graphics queue");
		return;
	}
	m_gpuTsState = 1;
	cemuLog_log(LogType::Force, "Vulkan: GPU time per render pass is measured (timestamp period {} ns, {} valid bits)", m_gpuTsPeriod, families[m_indices.graphicsFamily].timestampValidBits);
}

void VulkanRenderer::gpuTs_passBegin(uint64 key)
{
	m_gpuTsPassOpen = false;
	if (m_gpuTsState == 0)
		gpuTs_init();
	if (m_gpuTsState != 1)
		return;
	const size_t idx = m_commandBufferIndex;
	auto& keys = m_gpuTsKeys[idx];
	if (keys.size() >= kGpuTsMaxPasses)
		return;
	if (m_gpuTsPools[idx] == VK_NULL_HANDLE)
	{
		VkQueryPoolCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
		info.queryType = VK_QUERY_TYPE_TIMESTAMP;
		info.queryCount = kGpuTsMaxPasses * 2;
		if (vkCreateQueryPool(m_logicalDevice, &info, nullptr, &m_gpuTsPools[idx]) != VK_SUCCESS)
		{
			m_gpuTsPools[idx] = VK_NULL_HANDLE;
			m_gpuTsState = -1;
			return;
		}
	}
	if (keys.empty())
		vkCmdResetQueryPool(m_state.currentCommandBuffer, m_gpuTsPools[idx], 0, kGpuTsMaxPasses * 2);
	const uint32 passIndex = (uint32)keys.size();
	keys.push_back(key);
	vkCmdWriteTimestamp(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_gpuTsPools[idx], passIndex * 2);
	m_gpuTsPassOpen = true;
}

void VulkanRenderer::gpuTs_passEnd()
{
	if (!m_gpuTsPassOpen)
		return;
	m_gpuTsPassOpen = false;
	const size_t idx = m_commandBufferIndex;
	const uint32 passIndex = (uint32)m_gpuTsKeys[idx].size() - 1;
	vkCmdWriteTimestamp(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_gpuTsPools[idx], passIndex * 2 + 1);
}

void VulkanRenderer::gpuTs_collect(size_t cmdBufferIndex)
{
	auto& keys = m_gpuTsKeys[cmdBufferIndex];
	if (keys.empty() || m_gpuTsPools[cmdBufferIndex] == VK_NULL_HANDLE)
		return;
	std::vector<uint64> results(keys.size() * 2);
	const VkResult r = vkGetQueryPoolResults(m_logicalDevice, m_gpuTsPools[cmdBufferIndex], 0, (uint32)results.size(), results.size() * sizeof(uint64), results.data(), sizeof(uint64), VK_QUERY_RESULT_64_BIT);
	if (r == VK_SUCCESS)
	{
		for (size_t i = 0; i < keys.size(); i++)
		{
			if (results[i * 2 + 1] >= results[i * 2])
				ClaudeDiag::AddGpuTime(keys[i], (uint64_t)((double)(results[i * 2 + 1] - results[i * 2]) * m_gpuTsPeriod));
		}
	}
	keys.clear();
}

void VulkanRenderer::draw_endRenderPass(std::source_location loc)
{
	if (!m_state.activeRenderpassFBO)
		return;
	ClaudeDiag::NotePassEnd(loc.file_name(), loc.line());
	if (m_featureControl.deviceExtensions.dynamic_rendering)
		vkCmdEndRenderingKHR(m_state.currentCommandBuffer);
	else
		vkCmdEndRenderPass(m_state.currentCommandBuffer);
	gpuTs_passEnd();
	sync_RenderPassStoreTextures(m_state.activeRenderpassFBO);
	m_state.activeRenderpassFBO = nullptr;
}

void LatteDraw_handleSpecialState8_clearAsDepth();

// transfer depth buffer data to color buffer
void VulkanRenderer::draw_handleSpecialState5()
{
	LatteMRT::UpdateCurrentFBO();
	LatteRenderTarget_updateViewport();

	LatteTextureView* colorBuffer = LatteMRT::GetColorAttachment(0);
	LatteTextureView* depthBuffer = LatteMRT::GetDepthAttachment();

	sint32 vpWidth, vpHeight;
	LatteMRT::GetVirtualViewportDimensions(vpWidth, vpHeight);

	surfaceCopy_copySurfaceWithFormatConversion(
		depthBuffer->baseTexture, depthBuffer->firstMip, depthBuffer->firstSlice,
		colorBuffer->baseTexture, colorBuffer->firstMip, colorBuffer->firstSlice,
		vpWidth, vpHeight);
}

void VulkanRenderer::draw_beginSequence()
{
	m_state.drawSequenceSkip = false;

	bool streamoutEnable = LatteGPUState.contextRegister[mmVGT_STRMOUT_EN] != 0;

	if (streamoutEnable && GetConfig().vk_skip_streamout)
	{
		// test option: skip stream-out drawcalls (each one ends the render pass, which is expensive on tile-based GPUs)
		m_state.drawSequenceSkip = true;
		return;
	}

	// update shader state
	LatteSHRC_UpdateActiveShaders();
	if (LatteGPUState.activeShaderHasError)
	{
		cemuLog_logDebugOnce(LogType::Force, "Skipping drawcalls due to shader error");
		m_state.drawSequenceSkip = true;
		cemu_assert_debug(false);
		return;
	}

	// update render target and texture state
	LatteGPUState.requiresTextureBarrier = false;
	while (true)
	{
		LatteGPUState.repeatTextureInitialization = false;
		if (!LatteMRT::UpdateCurrentFBO())
		{
			debug_printf("Rendertarget invalid\n");
			m_state.drawSequenceSkip = true;
			return; // no render target
		}

		if (!hasValidFramebufferAttached && !streamoutEnable)
		{
			debug_printf("Drawcall with no color buffer or depth buffer attached\n");
			m_state.drawSequenceSkip = true;
			return; // no render target
		}
		LatteTexture_updateTextures();
		if (!LatteGPUState.repeatTextureInitialization)
			break;
	}

	// apply render target
	LatteMRT::ApplyCurrentState();

	// viewport and scissor box
	LatteRenderTarget_updateViewport();
	LatteRenderTarget_updateScissorBox();

	// check for conditions which would turn the drawcalls into no-ops
	bool rasterizerEnable = LatteGPUState.contextNew.PA_CL_CLIP_CNTL.get_DX_RASTERIZATION_KILL() == false;

	// GX2SetSpecialState(0, true) enables DX_RASTERIZATION_KILL, but still expects depth writes to happen? -> Research which stages are disabled by DX_RASTERIZATION_KILL exactly
	// for now we use a workaround:
	if (!LatteGPUState.contextNew.PA_CL_VTE_CNTL.get_VPORT_X_OFFSET_ENA())
		rasterizerEnable = true;

	if (rasterizerEnable == false && streamoutEnable == false)
		m_state.drawSequenceSkip = true;
}

// Diagnostics: measure how much CPU time drawcalls take, split into drawcalls with and without stream-out.
// Prints one summary line per ~5 seconds to the log.

#if defined(__linux__)
#include <dirent.h>
#include <cstring>
#include <unistd.h>
#include <fstream>
#include <sstream>
#include <map>
#include <algorithm>
// Diagnostics: logs the busiest threads of the process (percent of one CPU core, and the core they last ran on)
static void ClaudeDiag_LogBusyThreads(double intervalSeconds)
{
	struct ThreadInfo { std::string name; uint64 ticks; int cpu; };
	static std::map<int, uint64> s_lastTicks;
	std::vector<std::pair<double, std::string>> result;
	DIR* dir = opendir("/proc/self/task");
	if (!dir)
		return;
	const long clkTck = sysconf(_SC_CLK_TCK);
	while (dirent* entry = readdir(dir))
	{
		int tid = atoi(entry->d_name);
		if (tid <= 0)
			continue;
		std::ifstream f(std::string("/proc/self/task/") + entry->d_name + "/stat");
		std::string line;
		if (!std::getline(f, line))
			continue;
		size_t open = line.find('(');
		size_t close = line.rfind(')');
		if (open == std::string::npos || close == std::string::npos)
			continue;
		std::string name = line.substr(open + 1, close - open - 1);
		std::istringstream rest(line.substr(close + 2));
		std::string tok;
		uint64 utime = 0, stime = 0;
		int cpu = -1;
		for (int i = 3; rest >> tok; i++)
		{
			if (i == 14) utime = strtoull(tok.c_str(), nullptr, 10);
			else if (i == 15) stime = strtoull(tok.c_str(), nullptr, 10);
			else if (i == 39) { cpu = atoi(tok.c_str()); break; }
		}
		uint64 total = utime + stime;
		uint64 prev = s_lastTicks.count(tid) ? s_lastTicks[tid] : total;
		s_lastTicks[tid] = total;
		double pct = (double)(total - prev) / (double)clkTck / intervalSeconds * 100.0;
		if (pct >= 5.0)
			result.emplace_back(pct, fmt::format("{}({}) {:.0f}% core{}", name, tid, pct, cpu));
	}
	closedir(dir);
	std::sort(result.begin(), result.end(), [](auto& a, auto& b) { return a.first > b.first; });
	std::string out;
	for (size_t i = 0; i < result.size() && i < 10; i++)
	{
		out += result[i].second;
		out += "; ";
	}
	cemuLog_log(LogType::Force, "BusyThreads: {}", out);
}

// Diagnostics: memory situation of the phone and how often this process had to wait for memory (page faults)
static void ClaudeDiag_LogMemory()
{
	auto readKb = [](const char* path, const char* key) -> long {
		std::ifstream f(path);
		std::string line;
		size_t keyLen = strlen(key);
		while (std::getline(f, line))
		{
			if (line.compare(0, keyLen, key) == 0)
				return atol(line.c_str() + keyLen);
		}
		return -1;
	};
	long memAvail = readKb("/proc/meminfo", "MemAvailable:");
	long swapFree = readKb("/proc/meminfo", "SwapFree:");
	long swapTotal = readKb("/proc/meminfo", "SwapTotal:");
	long rss = readKb("/proc/self/status", "VmRSS:");
	// page faults of this process
	static uint64 s_lastMinFlt = 0, s_lastMajFlt = 0;
	uint64 minFlt = 0, majFlt = 0;
	{
		std::ifstream f("/proc/self/stat");
		std::string line;
		if (std::getline(f, line))
		{
			size_t close = line.rfind(')');
			if (close != std::string::npos)
			{
				std::istringstream rest(line.substr(close + 2));
				std::string tok;
				for (int i = 3; rest >> tok; i++)
				{
					if (i == 10) minFlt = strtoull(tok.c_str(), nullptr, 10);
					else if (i == 12) { majFlt = strtoull(tok.c_str(), nullptr, 10); break; }
				}
			}
		}
	}
	// threads that are stuck waiting for I/O or memory (state D)
	int dState = 0, total = 0;
	std::string dNames;
	if (DIR* dir = opendir("/proc/self/task"))
	{
		while (dirent* entry = readdir(dir))
		{
			if (atoi(entry->d_name) <= 0)
				continue;
			std::ifstream f(std::string("/proc/self/task/") + entry->d_name + "/stat");
			std::string line;
			if (!std::getline(f, line))
				continue;
			size_t open = line.find('('), close = line.rfind(')');
			if (open == std::string::npos || close == std::string::npos)
				continue;
			total++;
			if (line[close + 2] == 'D')
			{
				dState++;
				if (dNames.size() < 120)
					dNames += line.substr(open + 1, close - open - 1) + " ";
			}
		}
		closedir(dir);
	}
	cemuLog_log(LogType::Force, "Memory: free for apps={} MB, swap used={}/{} MB, game process uses={} MB | page faults last 5s: minor={}, major={} | threads in I/O-or-memory wait right now: {}/{} {}",
		memAvail / 1024, (swapTotal - swapFree) / 1024, swapTotal / 1024, rss / 1024,
		minFlt - s_lastMinFlt, majFlt - s_lastMajFlt, dState, total, dNames);
	s_lastMinFlt = minFlt;
	s_lastMajFlt = majFlt;
}
#endif

#if defined(__linux__)
#include <dlfcn.h>
#include <signal.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <cxxabi.h>
#include <thread>
#include <atomic>
#include <unordered_map>
// Diagnostics: a very small sampling profiler. A helper thread interrupts the game threads every few milliseconds and records where they were
// (the program counter and the return address). The report shows which functions the time is spent in.
namespace ClaudeProf
{
	struct Sample { uint32_t slot; uint64_t pc; uint64_t lr; };
	static constexpr uint32_t kMaxSamples = 32768;
	static Sample s_samples[kMaxSamples];
	static std::atomic<uint32_t> s_head{ 0 };
	static constexpr int kMaxTargets = 8;
	static std::atomic<int> s_targetTid[kMaxTargets];
	static char s_targetName[kMaxTargets][24];
	static std::atomic<bool> s_started{ false };
	static const int kSignal = SIGRTMIN + 3;

	static void Handler(int, siginfo_t*, void* ctx)
	{
		const int tid = (int)syscall(SYS_gettid);
		int slot = -1;
		for (int i = 0; i < kMaxTargets; i++)
		{
			if (s_targetTid[i].load(std::memory_order_relaxed) == tid)
			{
				slot = i;
				break;
			}
		}
		if (slot < 0)
			return;
		const uint32_t idx = s_head.fetch_add(1, std::memory_order_relaxed);
		if (idx >= kMaxSamples)
			return;
		uint64_t pc = 0, lr = 0;
#if defined(__aarch64__)
		ucontext_t* uc = (ucontext_t*)ctx;
		pc = uc->uc_mcontext.pc;
		lr = uc->uc_mcontext.regs[30];
#endif
		s_samples[idx] = { (uint32_t)slot, pc, lr };
	}

	static void ScanTargets()
	{
		int found = 0;
		DIR* dir = opendir("/proc/self/task");
		if (!dir)
			return;
		int tids[kMaxTargets];
		char names[kMaxTargets][24];
		while (dirent* entry = readdir(dir))
		{
			int tid = atoi(entry->d_name);
			if (tid <= 0 || found >= kMaxTargets)
				continue;
			char path[64];
			snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
			FILE* f = fopen(path, "r");
			if (!f)
				continue;
			char name[32] = {};
			if (fgets(name, sizeof(name), f))
			{
				name[strcspn(name, "\n")] = 0;
				if (strncmp(name, "LatteThread", 11) == 0 || strncmp(name, "OSSched", 7) == 0)
				{
					tids[found] = tid;
					snprintf(names[found], sizeof(names[found]), "%s", name);
					found++;
				}
			}
			fclose(f);
		}
		closedir(dir);
		for (int i = 0; i < kMaxTargets; i++)
		{
			if (i < found)
			{
				snprintf(s_targetName[i], sizeof(s_targetName[i]), "%s", names[i]);
				s_targetTid[i].store(tids[i]);
			}
			else
				s_targetTid[i].store(0);
		}
	}

	static void SamplerThread()
	{
		struct sigaction sa{};
		sa.sa_sigaction = Handler;
		sa.sa_flags = SA_SIGINFO | SA_RESTART;
		sigemptyset(&sa.sa_mask);
		sigaction(kSignal, &sa, nullptr);
		const pid_t pid = getpid();
		for (uint32_t iter = 0;; iter++)
		{
			if (iter % 300 == 0)
				ScanTargets();
			for (int i = 0; i < kMaxTargets; i++)
			{
				const int tid = s_targetTid[i].load();
				if (tid > 0)
					syscall(SYS_tgkill, pid, tid, kSignal);
			}
			struct timespec ts = { 0, 3 * 1000 * 1000 };
			nanosleep(&ts, nullptr);
		}
	}

	static std::string FuncName(uint64_t pc, std::unordered_map<uint64_t, std::string>& cache)
	{
		auto it = cache.find(pc);
		if (it != cache.end())
			return it->second;
		std::string result;
		Dl_info info{};
		if (pc != 0 && dladdr((void*)pc, &info) && info.dli_fname)
		{
			if (info.dli_sname)
			{
				int status = 0;
				char* dem = abi::__cxa_demangle(info.dli_sname, nullptr, nullptr, &status);
				result = (status == 0 && dem) ? dem : info.dli_sname;
				free(dem);
			}
			else
			{
				const char* base = strrchr(info.dli_fname, '/');
				result = fmt::format("{}+0x{:x}", base ? base + 1 : info.dli_fname, ((pc - (uint64_t)info.dli_fbase) >> 6) << 6);
			}
		}
		else
			result = "(generated code)";
		if (result.size() > 100)
			result.resize(100);
		cache[pc] = result;
		return result;
	}

	static void LogReport()
	{
		if (!s_started.exchange(true))
		{
			std::thread(SamplerThread).detach();
			return;
		}
		static std::vector<Sample> s_copy;
		const uint32_t n = std::min<uint32_t>(s_head.exchange(0), kMaxSamples);
		s_copy.assign(s_samples, s_samples + n);
		static std::unordered_map<uint64_t, std::string> s_cache;
		struct PerThread { uint64_t total = 0; std::map<std::string, uint64_t> leaf; };
		PerThread threads[kMaxTargets];
		std::map<std::string, uint64_t> pairs;
		for (const Sample& smp : s_copy)
		{
			if (smp.slot >= kMaxTargets)
				continue;
			const std::string leaf = FuncName(smp.pc, s_cache);
			threads[smp.slot].total++;
			threads[smp.slot].leaf[leaf]++;
			if (leaf != "(generated code)")
				pairs[fmt::format("{}  <-  {}", leaf, FuncName(smp.lr, s_cache))]++;
		}
		for (int i = 0; i < kMaxTargets; i++)
		{
			if (threads[i].total < 50)
				continue;
			std::vector<std::pair<uint64_t, std::string>> v;
			for (auto& kv : threads[i].leaf)
				v.emplace_back(kv.second, kv.first);
			std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
			std::string out;
			for (size_t k = 0; k < v.size() && k < 14; k++)
				out += fmt::format("\n    {:4.1f}% {}", v[k].first * 100.0 / threads[i].total, v[k].second);
			cemuLog_log(LogType::Force, "CpuSamples(5s) {} ({} samples):{}", s_targetName[i], threads[i].total, out);
		}
		std::vector<std::pair<uint64_t, std::string>> pv;
		for (auto& kv : pairs)
			pv.emplace_back(kv.second, kv.first);
		std::sort(pv.begin(), pv.end(), [](auto& a, auto& b) { return a.first > b.first; });
		std::string pout;
		for (size_t k = 0; k < pv.size() && k < 14; k++)
			pout += fmt::format("\n    {} samples: {}", pv[k].first, pv[k].second);
		cemuLog_log(LogType::Force, "CpuSamples(5s) most common call pairs (all threads):{}", pout);
	}
}
#endif

#if defined(__linux__)
// Diagnostics: current CPU clock per core (MHz) and a few temperatures, if the system lets the app read them
static std::string ClaudeDiag_ReadSystemInfo()
{
	std::string out = "cpu MHz:";
	for (int i = 0; i < 8; i++)
	{
		long khz = -1;
		for (const char* name : { "scaling_cur_freq", "cpuinfo_cur_freq" })
		{
			std::ifstream f(fmt::format("/sys/devices/system/cpu/cpu{}/cpufreq/{}", i, name));
			if (f >> khz)
				break;
			khz = -1;
		}
		if (khz < 0)
			out += " ?";
		else
			out += fmt::format(" {}", khz / 1000);
	}
	out += " | temp:";
	int shown = 0;
	for (int z = 0; z < 40 && shown < 8; z++)
	{
		std::ifstream ft(fmt::format("/sys/class/thermal/thermal_zone{}/temp", z));
		std::ifstream fn(fmt::format("/sys/class/thermal/thermal_zone{}/type", z));
		long milli;
		std::string type;
		if ((ft >> milli) && (fn >> type))
		{
			out += fmt::format(" {}={:.0f}C", type, milli / 1000.0);
			shown++;
		}
	}
	if (shown == 0)
		out += " ?";
	return out;
}
#endif

namespace ClaudeDiag
{
	bool detailedLog = false;
	std::atomic<uint64_t> gpuFenceWaitNs{ 0 };
	std::atomic<uint64_t> gpuFenceWaitCount{ 0 };
	std::atomic<uint64_t> acquireWaitNs{ 0 };
	std::atomic<uint64_t> presentNs{ 0 };
	std::atomic<uint64_t> presentCount{ 0 };
	std::atomic<uint64_t> renderPassBegins{ 0 };
	std::atomic<uint64_t> drawBarriers{ 0 };
	std::atomic<uint64_t> uploadHoisted{ 0 };
	std::atomic<uint64_t> uploadInline{ 0 };
	std::atomic<uint64_t> uploadHoistedBytes{ 0 };
	std::atomic<uint64_t> drawDoneCalls{ 0 };
	std::atomic<uint64_t> drawDoneSyncs{ 0 };
	std::atomic<uint64_t> drawDoneSyncNs{ 0 };
	std::atomic<uint64_t> texDecodeNs{ 0 };
	std::atomic<uint64_t> texUploadNs{ 0 };
	std::atomic<uint64_t> texCount{ 0 };
	std::atomic<uint64_t> texBytes{ 0 };
	std::atomic<uint64_t> fsOpenNs{ 0 };
	std::atomic<uint64_t> fsOpenCount{ 0 };
	std::atomic<uint64_t> fsOpenFailCount{ 0 };
	std::atomic<uint64_t> fsReadNs{ 0 };
	std::atomic<uint64_t> fsReadCount{ 0 };
	std::atomic<uint64_t> fsReadBytes{ 0 };

	struct PassGroup { uint64_t passes = 0, draws = 0, barriers = 0, gpuNs = 0, gpuPasses = 0; };
	static std::map<uint64_t, PassGroup> s_groups;
	static PassGroup* s_curGroup = nullptr;
	static std::map<std::pair<const char*, unsigned>, uint64_t> s_endSites;
	uint64_t MakeGroupKey(uint32_t width, uint32_t height, uint32_t colorCount, uint32_t bpp, bool hasDepth)
	{
		return (uint64_t)(width & 0xFFFF) | ((uint64_t)(height & 0xFFFF) << 16) | ((uint64_t)(colorCount & 0xF) << 32) | ((uint64_t)(bpp & 0xFF) << 36) | ((uint64_t)(hasDepth ? 1 : 0) << 44);
	}
	void AddGpuTime(uint64_t groupKey, uint64_t ns)
	{
		PassGroup& g = s_groups[groupKey];
		g.gpuNs += ns;
		g.gpuPasses++;
	}
	void NotePassBegin(uint32_t width, uint32_t height, uint32_t colorCount, uint32_t bpp, bool hasDepth)
	{
		if (!detailedLog)
			return;
		uint64_t key = MakeGroupKey(width, height, colorCount, bpp, hasDepth);
		s_curGroup = &s_groups[key];
		s_curGroup->passes++;
	}
	void NoteDraw()
	{
		if (s_curGroup)
			s_curGroup->draws++;
	}
	void NoteBarrier()
	{
		if (s_curGroup)
			s_curGroup->barriers++;
	}
	void NotePassEnd(const char* file, unsigned line)
	{
		if (!detailedLog)
			return;
		s_endSites[{ file, line }]++;
	}
	std::string TakeGroupReport()
	{
		std::vector<std::pair<uint64_t, uint64_t>> v; // (gpu time or passes, key)
		uint64_t totalGpuNs = 0;
		for (auto& kv : s_groups)
		{
			v.emplace_back(kv.second.gpuNs ? kv.second.gpuNs : kv.second.passes, kv.first);
			totalGpuNs += kv.second.gpuNs;
		}
		std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
		std::string out = fmt::format("\n    total GPU time inside render passes: {:.0f} ms", totalGpuNs / 1e6);
		for (size_t i = 0; i < v.size() && i < 14; i++)
		{
			const uint64_t key = v[i].second;
			const PassGroup& g = s_groups[key];
			out += fmt::format("\n    [{}x{} c{} {}bpp {}] gpu={:.0f} ms ({} timed passes) | passes={} draws={} barriers={}", key & 0xFFFF, (key >> 16) & 0xFFFF, (key >> 32) & 0xF, (key >> 36) & 0xFF, ((key >> 44) & 1) ? "depth" : "nodepth", g.gpuNs / 1e6, g.gpuPasses, g.passes, g.draws, g.barriers);
		}
		std::vector<std::pair<uint64_t, std::pair<const char*, unsigned>>> e;
		for (auto& kv : s_endSites)
			e.emplace_back(kv.second, kv.first);
		std::sort(e.begin(), e.end(), [](auto& a, auto& b) { return a.first > b.first; });
		out += "\n    passes ended by:";
		for (size_t i = 0; i < e.size() && i < 8; i++)
		{
			const char* name = e[i].second.first;
			const char* slash = strrchr(name, '/');
			out += fmt::format(" {}:{}={}", slash ? slash + 1 : name, e[i].second.second, e[i].first);
		}
		s_groups.clear();
		s_endSites.clear();
		s_curGroup = nullptr;
		return out;
	}

	static std::mutex s_texFormatMutex;
	static std::map<uint32_t, std::pair<uint64_t, uint64_t>> s_texFormats; // latte format -> (count, bytes)
	void RecordTexFormat(uint32_t latteFormat, uint64_t bytes)
	{
		if (!detailedLog)
			return;
		std::lock_guard<std::mutex> lock(s_texFormatMutex);
		auto& e = s_texFormats[latteFormat];
		e.first++;
		e.second += bytes;
	}
	std::string TakeTexFormatReport()
	{
		std::lock_guard<std::mutex> lock(s_texFormatMutex);
		std::string out;
		for (auto& kv : s_texFormats)
		{
			const char* name = "";
			switch (kv.first & 0x3F)
			{
			case 0x31: name = "BC1"; break;
			case 0x32: name = "BC2"; break;
			case 0x33: name = "BC3"; break;
			case 0x34: name = "BC4"; break;
			case 0x35: name = "BC5"; break;
			default: break;
			}
			out += fmt::format(" 0x{:03x}{}{}{}={}x/{}MB", kv.first, name[0] ? "(" : "", name, name[0] ? ")" : "", kv.second.first, kv.second.second / (1024 * 1024));
		}
		s_texFormats.clear();
		return out;
	}
}

// Experimental: skip small render passes whose complete input is identical to the previous time the same target was drawn
namespace ClaudeMemo
{
	struct Entry
	{
		uint64 regs, uni, mem, tex;
		uint32 numTargets;
		LatteTexture* targets[8]; // all color targets of the pass (targets[0] is the key)
		uint64 targetCounters[8];
	};
	struct RegRange { uint32 start; uint32 count; };
	// state registers that influence rendering. Skipped on purpose: depth buffer registers (0xA000-0xA00F, no depth attachment is allowed here),
	// and the buffer address registers (uniform/vertex blocks at 0xE250.., 0xE7E0.., 0xE8C0..), because the content of the buffers that are really used is hashed separately.
	// Also skipped: shader interface registers (SQ_VTX_SEMANTIC 0xA0E0-0xA0FF, SPI_VS_OUT_ID/SPI_PS_INPUT_CNTL 0xA184-0xA1B0): the shader identity (base hash + aux hash) covers those.
	static const RegRange s_regRanges[4] = { { 0xA010, 0xD0 }, { 0xA100, 0x84 }, { 0xA1B1, 0x24F }, { 0x2200, 0x100 } };
	static std::unordered_map<LatteTexture*, Entry> s_entries;
	// targets whose passes keep changing are not checked for a while (saves the cost of hashing everything every time)
	struct Backoff { uint32 missStreak = 0; uint32 skipLeft = 0; };
	static std::unordered_map<LatteTexture*, Backoff> s_backoff;
	static uint64 s_backoffSkipped = 0;
	static bool s_pendingValid = false;
	static LatteTexture* s_pendingTex = nullptr;
	static Entry s_pendingEntry{};
	static uint32 s_seqExecuted = 0;
	static uint32 s_seqSkipped = 0;
	static bool s_forceFirst = false;
	// statistics (reset every report)
	static uint64 s_checked = 0, s_hit = 0, s_miss = 0, s_mrtChecked = 0, s_mrtHit = 0;
	static uint64 s_missNew = 0, s_missTarget = 0, s_missRegs = 0, s_missUni = 0, s_missMem = 0, s_missTex = 0;
	static uint64 s_inelig[8] = {};
	static const char* const s_ineligNames[8] = { "not first draw", "depth or large extra target", "streamout/GS", "remapped uniforms", "reads own target", "buffer too large", "no shader", "other" };

	static inline uint64 HashWords(uint64 h, const uint32* p, size_t n)
	{
		for (size_t i = 0; i < n; i++)
		{
			h ^= p[i];
			h *= 0x100000001b3ULL;
			h = std::rotl<uint64>(h, 13);
		}
		return h;
	}
	static inline uint64 HashU64(uint64 h, uint64 v)
	{
		h ^= v;
		h *= 0x100000001b3ULL;
		return std::rotl<uint64>(h, 13);
	}
	static std::string TakeReport()
	{
		std::string out = fmt::format("small passes checked={} (with several outputs: {}), reused (skipped)={} (with several outputs: {}), not reusable={} (first time={}, target changed={}, state regs changed={}, uniforms changed={}, vertex/index data changed={}, input textures changed={}) | not eligible:",
			s_checked, s_mrtChecked, s_hit, s_mrtHit, s_miss, s_missNew, s_missTarget, s_missRegs, s_missUni, s_missMem, s_missTex);
		for (int i = 0; i < 8; i++)
			if (s_inelig[i])
				out += fmt::format(" {}={}", s_ineligNames[i], s_inelig[i]);
		out += fmt::format(" | not checked (backoff)={}", s_backoffSkipped);
		s_backoffSkipped = 0;
		s_checked = s_hit = s_miss = s_mrtChecked = s_mrtHit = 0;
		s_missNew = s_missTarget = s_missRegs = s_missUni = s_missMem = s_missTex = 0;
		for (auto& v : s_inelig)
			v = 0;
		return out;
	}
}

namespace
{
	struct DrawStats
	{
		uint64 drawCount = 0;
		uint64 streamoutDrawCount = 0;
		uint64 drawNs = 0;
		uint64 streamoutDrawNs = 0;
		uint64 invalidPipelineCount = 0;
		std::chrono::steady_clock::time_point lastReport = std::chrono::steady_clock::now();
	};
	DrawStats s_drawStats;

	struct DrawStatsScope
	{
		std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
		bool streamout;
		bool counted;
		explicit DrawStatsScope(bool isStreamout, bool countDraw = true) : streamout(isStreamout), counted(countDraw) {}
		~DrawStatsScope()
		{
			auto now = std::chrono::steady_clock::now();
			uint64 ns = (uint64)std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count();
			if (counted)
			{
				s_drawStats.drawCount++;
				s_drawStats.drawNs += ns;
			}
			if (counted && streamout)
			{
				s_drawStats.streamoutDrawCount++;
				s_drawStats.streamoutDrawNs += ns;
			}
			if (now - s_drawStats.lastReport > std::chrono::seconds(5))
			{
				cemuLog_log(LogType::Force, "DrawStats(5s): draws={} (cpu {} ms), streamout draws={} (cpu {} ms), draws skipped for invalid pipeline={}",
					s_drawStats.drawCount, s_drawStats.drawNs / 1000000, s_drawStats.streamoutDrawCount, s_drawStats.streamoutDrawNs / 1000000, s_drawStats.invalidPipelineCount);
				cemuLog_log(LogType::Force, "DrawDone(5s): GX2DrawDone calls by the game={}, full GPU waits={} (GPU thread waited {} ms in total)",
					ClaudeDiag::drawDoneCalls.exchange(0), ClaudeDiag::drawDoneSyncs.exchange(0), ClaudeDiag::drawDoneSyncNs.exchange(0) / 1000000);
				{
					static uint32 s_lastGameFrameCounter = LatteGPUState.frameCounter;
					uint32 gameFrames = LatteGPUState.frameCounter - s_lastGameFrameCounter;
					s_lastGameFrameCounter = LatteGPUState.frameCounter;
					cemuLog_log(LogType::Force, "GameFrames(5s): emulated game frames={} ({:.1f}/s)", gameFrames, gameFrames / 5.0);
				}
				cemuLog_log(LogType::Force, "FrameStats(5s): frames presented={}, waiting for GPU={} ms ({} waits), waiting for next screen image={} ms, in present call={} ms",
					ClaudeDiag::presentCount.exchange(0), ClaudeDiag::gpuFenceWaitNs.exchange(0) / 1000000, ClaudeDiag::gpuFenceWaitCount.exchange(0), ClaudeDiag::acquireWaitNs.exchange(0) / 1000000, ClaudeDiag::presentNs.exchange(0) / 1000000);
				cemuLog_log(LogType::Force, "FileIO(5s): game file opens={} (not found: {}, {} ms), reads={} ({} MB, {} ms)",
					ClaudeDiag::fsOpenCount.exchange(0), ClaudeDiag::fsOpenFailCount.exchange(0), ClaudeDiag::fsOpenNs.exchange(0) / 1000000,
					ClaudeDiag::fsReadCount.exchange(0), ClaudeDiag::fsReadBytes.exchange(0) / (1024 * 1024), ClaudeDiag::fsReadNs.exchange(0) / 1000000);
#if BOOST_PLAT_ANDROID
				cemuLog_log(LogType::Force, "FileCache: {}", FilesystemAndroid::GetPrefetchStats());
#endif
				if (ClaudeDiag::detailedLog)
				{
					cemuLog_log(LogType::Force, "DrawDone(5s): GX2DrawDone calls by the game={}, full GPU waits={} (GPU thread waited {} ms in total)",
						ClaudeDiag::drawDoneCalls.exchange(0), ClaudeDiag::drawDoneSyncs.exchange(0), ClaudeDiag::drawDoneSyncNs.exchange(0) / 1000000);
					cemuLog_log(LogType::Force, "RenderPasses(5s): render passes started={}, barriers between draws={}, buffer uploads: before drawing={} ({} KB), in the middle of drawing (ends render pass)={}",
						ClaudeDiag::renderPassBegins.exchange(0), ClaudeDiag::drawBarriers.exchange(0), ClaudeDiag::uploadHoisted.exchange(0), ClaudeDiag::uploadHoistedBytes.exchange(0) / 1024, ClaudeDiag::uploadInline.exchange(0));
					cemuLog_log(LogType::Force, "ReuseSmallPasses(5s): {}", ClaudeMemo::TakeReport());
#if defined(__linux__)
					cemuLog_log(LogType::Force, "System: {}", ClaudeDiag_ReadSystemInfo());
					ClaudeDiag_LogBusyThreads(std::chrono::duration<double>(now - s_drawStats.lastReport).count());
					ClaudeDiag_LogMemory();
					ClaudeProf::LogReport();
#endif
					cemuLog_log(LogType::Force, "TextureStats(5s): slices converted={}, converted data={} MB, cpu convert={} ms, upload call={} ms",
						ClaudeDiag::texCount.exchange(0), ClaudeDiag::texBytes.exchange(0) / (1024 * 1024), ClaudeDiag::texDecodeNs.exchange(0) / 1000000, ClaudeDiag::texUploadNs.exchange(0) / 1000000);
					cemuLog_log(LogType::Force, "TextureFormats(5s) (surface format = slices/converted MB):{}", ClaudeDiag::TakeTexFormatReport());
					cemuLog_log(LogType::Force, "RenderTargetGroups(5s) (most passes first):{}", ClaudeDiag::TakeGroupReport());
					cemuLog_log(LogType::Force, "GameThreadWaits(5s) (time game threads spent blocked, biggest first):{}", ClaudeWait_TakeReport());
				}
				s_drawStats = DrawStats();
			}
		}
	};
}

bool VulkanRenderer::draw_claudeMemoCheck(bool isFirst, uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType)
{
	using namespace ClaudeMemo;
	LatteTextureView* color0 = LatteMRT::GetColorAttachment(0);
	if (!color0 || !color0->baseTexture)
		return false;
	LatteTexture* target = color0->baseTexture;
	sint32 tw = 0, th = 0;
	target->GetEffectiveSize(tw, th, color0->firstMip);
	if (tw > 128 || th > 128)
		return false; // not a small pass
	s_checked++;
	Backoff& backoff = s_backoff[target];
	if (backoff.skipLeft > 0)
	{
		backoff.skipLeft--;
		s_backoffSkipped++;
		s_pendingValid = false;
		return false;
	}
	if (!isFirst)
	{
		s_pendingValid = false;
		s_entries.erase(target);
		s_inelig[0]++;
		return false;
	}
	// all color targets of the pass must be small too
	LatteTexture* allTargets[8] = {};
	uint32 numTargets = 0;
	allTargets[numTargets++] = target;
	for (uint32 i = 1; i < 8; i++)
	{
		LatteTextureView* extraView = LatteMRT::GetColorAttachment(i);
		if (!extraView)
			continue;
		sint32 ew = 0, eh = 0;
		if (!extraView->baseTexture)
		{
			s_inelig[1]++;
			return false;
		}
		extraView->baseTexture->GetEffectiveSize(ew, eh, extraView->firstMip);
		if (ew > 128 || eh > 128)
		{
			s_inelig[1]++;
			return false;
		}
		allTargets[numTargets++] = extraView->baseTexture;
	}
	if (numTargets > 1)
		s_mrtChecked++;
	if (LatteMRT::GetDepthAttachment())
	{
		s_inelig[1]++;
		return false;
	}
	if (LatteGPUState.contextRegister[mmVGT_STRMOUT_EN] != 0 || LatteSHRC_GetActiveGeometryShader())
	{
		s_inelig[2]++;
		return false;
	}
	LatteDecompilerShader* vs = LatteSHRC_GetActiveVertexShader();
	LatteDecompilerShader* ps = LatteSHRC_GetActivePixelShader();
	if (!vs || !ps)
	{
		s_inelig[6]++;
		return false;
	}

	// ---- state registers
	Entry cur{};
	uint64 hRegs = 0x1234567;
	for (const auto& r : s_regRanges)
		hRegs = HashWords(hRegs, LatteGPUState.contextRegister + r.start, r.count);
	// registers of the texture units and samplers that the shaders really use
	{
		LatteDecompilerShader* texShaders[2] = { vs, ps };
		for (int si = 0; si < 2; si++)
		{
			LatteDecompilerShader* sh = texShaders[si];
			const sint32 texCount = sh->resourceMapping.getTextureCount();
			for (int i = 0; i < texCount; ++i)
			{
				const auto relUnit = sh->resourceMapping.getTextureUnitFromBindingPoint(i);
				const uint32 resBase = ((si == 0) ? Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_VS : Latte::REGADDR::SQ_TEX_RESOURCE_WORD0_N_PS) + relUnit * 7;
				hRegs = HashWords(hRegs, LatteGPUState.contextRegister + resBase, 7);
				uint32 samplerIndex = sh->textureUnitSamplerAssignment[relUnit];
				if (samplerIndex != LATTE_DECOMPILER_SAMPLER_NONE)
				{
					samplerIndex += LatteDecompiler_getTextureSamplerBaseIndex(sh->shaderType);
					hRegs = HashWords(hRegs, LatteGPUState.contextRegister + Latte::REGADDR::SQ_TEX_SAMPLER_WORD0_0 + samplerIndex * 3, 3);
				}
			}
		}
	}
	hRegs = HashU64(hRegs, count);
	hRegs = HashU64(hRegs, instanceCount);
	hRegs = HashU64(hRegs, baseVertex);
	hRegs = HashU64(hRegs, baseInstance);
	hRegs = HashU64(hRegs, (uint64)indexType);

	// ---- shaders and uniforms
	uint64 hUni = 0x7654321;
	uint64 hMem = 0x1111111;
	uint32 memBudget = 16 * 1024;
	LatteDecompilerShader* shaders[2] = { vs, ps };
	const uint32 uniformBlockRegs[2] = { mmSQ_VTX_UNIFORM_BLOCK_START, mmSQ_PS_UNIFORM_BLOCK_START };
	for (int si = 0; si < 2; si++)
	{
		LatteDecompilerShader* sh = shaders[si];
		hUni = HashU64(hUni, sh->baseHash);
		hUni = HashU64(hUni, sh->auxHash);
		hUni = HashU64(hUni, (uint64)sh->uniformMode);
		if (sh->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CFILE && sh->uniform.loc_uniformRegister >= 0)
		{
			const uint32 aluConst = (si == 0) ? 0x400 : 0;
			hUni = HashWords(hUni, LatteGPUState.contextRegister + mmSQ_ALU_CONSTANT0_0 + aluConst, (size_t)sh->uniform.count_uniformRegister * 4);
		}
		else if (sh->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_REMAPPED)
		{
			// same sources as LatteBufferCache_LoadRemappedUniforms()
			const uint32 aluConst = (si == 0) ? 0x400 : 0;
			const uint32* aluConstBase = LatteGPUState.contextRegister + mmSQ_ALU_CONSTANT0_0 + aluConst;
			for (const auto& it : sh->list_remappedUniformEntries_register)
				hUni = HashWords(hUni, aluConstBase + it.indexOffset / 4, 4);
			for (const auto& bufferGroup : sh->list_remappedUniformEntries_bufferGroups)
			{
				MPTR physicalAddr = LatteGPUState.contextRegister[uniformBlockRegs[si] + bufferGroup.kcacheBankIdOffset / 4];
				hUni = HashU64(hUni, physicalAddr != MPTR_NULL ? 1 : 0); // the address itself is not part of the key, only the content
				if (physicalAddr == MPTR_NULL)
					continue;
				const uint8* uniformBase = memory_base + physicalAddr;
				for (const auto& it : bufferGroup.entries)
					hMem = HashWords(hMem, (const uint32*)(uniformBase + it.indexOffset), 4);
			}
		}
		else if (sh->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK)
		{
			for (const auto& buf : sh->list_quickBufferList)
			{
				const uint32 regBase = uniformBlockRegs[si] + buf.index * 7;
				MPTR addr = LatteGPUState.contextRegister[regBase + 0];
				uint32 size = std::min<uint32>(LatteGPUState.contextRegister[regBase + 1] + 1, buf.size);
				if (addr == MPTR_NULL || size > memBudget)
				{
					s_inelig[5]++;
					return false;
				}
				memBudget -= size;
				hMem = HashWords(hMem, (const uint32*)memory_getPointerFromPhysicalOffset(addr), size / 4);
			}
		}
	}

	// ---- vertex data and index data
	if (LatteFetchShader* fs = LatteSHRC_GetActiveFetchShader())
	{
		hUni = HashU64(hUni, fs->key);
		for (auto& bufferGroup : fs->bufferGroups)
		{
			const uint32 regBase = mmSQ_VTX_ATTRIBUTE_BLOCK_START + bufferGroup.attributeBufferIndex * 7;
			MPTR addr = LatteGPUState.contextRegister[regBase + 0];
			uint32 size = LatteGPUState.contextRegister[regBase + 1] + 1;
			hUni = HashWords(hUni, LatteGPUState.contextRegister + regBase + 2, 5); // stride/format words of the buffer resource
			if (addr == MPTR_NULL)
				continue;
			if (size > memBudget)
			{
				s_inelig[5]++;
				return false;
			}
			memBudget -= size;
			hMem = HashWords(hMem, (const uint32*)memory_getPointerFromPhysicalOffset(addr), size / 4);
		}
	}
	if (indexType != Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE::AUTO && indexDataMPTR != MPTR_NULL)
	{
		const uint32 indexBytes = count * ((((uint32)indexType) & 1) ? 4 : 2);
		if (indexBytes > memBudget)
		{
			s_inelig[5]++;
			return false;
		}
		hMem = HashWords(hMem, (const uint32*)memory_getPointerFromVirtualOffset(indexDataMPTR), indexBytes / 4);
	}

	// ---- input textures
	uint64 hTex = 0x2222222;
	for (int si = 0; si < 2; si++)
	{
		LatteDecompilerShader* sh = shaders[si];
		const sint32 textureCount = sh->resourceMapping.getTextureCount();
		for (int i = 0; i < textureCount; ++i)
		{
			const auto relativeUnit = sh->resourceMapping.getTextureUnitFromBindingPoint(i);
			uint32 hostUnit = relativeUnit + ((si == 0) ? LATTE_CEMU_VS_TEX_UNIT_BASE : LATTE_CEMU_PS_TEX_UNIT_BASE);
			LatteTextureViewVk* view = m_state.boundTexture[hostUnit];
			if (!view)
			{
				hTex = HashU64(hTex, 0xDEAD);
				continue;
			}
			LatteTexture* base = view->baseTexture;
			for (uint32 ti = 0; ti < numTargets; ti++)
			{
				if (base == allTargets[ti])
				{
					s_inelig[4]++;
					return false;
				}
			}
			hTex = HashU64(hTex, (uint64)(uintptr_t)view);
			hTex = HashU64(hTex, (uint64)(uintptr_t)base);
			hTex = HashU64(hTex, base->lastWriteEventCounter);
			hTex = HashU64(hTex, base->lastUpdateEventCounter);
			hTex = HashU64(hTex, base->texDataHash2);
			hTex = HashU64(hTex, base->reloadCount);
			hTex = HashU64(hTex, (uint64)view->firstMip | ((uint64)view->firstSlice << 16));
		}
	}

	cur.regs = hRegs;
	cur.uni = hUni;
	cur.mem = hMem;
	cur.tex = hTex;
	auto it = s_entries.find(target);
	if (it != s_entries.end())
	{
		const Entry& prev = it->second;
		bool targetsTouched = (prev.numTargets != numTargets);
		for (uint32 ti = 0; !targetsTouched && ti < numTargets; ti++)
			targetsTouched = (prev.targets[ti] != allTargets[ti] || prev.targetCounters[ti] != allTargets[ti]->lastWriteEventCounter);
		if (targetsTouched)
			s_missTarget++;
		else if (prev.regs != cur.regs)
			s_missRegs++;
		else if (prev.uni != cur.uni)
			s_missUni++;
		else if (prev.mem != cur.mem)
			s_missMem++;
		else if (prev.tex != cur.tex)
			s_missTex++;
		else
		{
			// identical input and the target has not been touched since: the result would be exactly the same
			s_hit++;
			if (numTargets > 1)
				s_mrtHit++;
			backoff.missStreak = 0;
			return true;
		}
		s_miss++;
	}
	else
	{
		s_missNew++;
		s_miss++;
	}
	if (++backoff.missStreak >= 30)
	{
		// this target has not been reusable 30 times in a row, so don't check it for the next 300 passes
		backoff.missStreak = 0;
		backoff.skipLeft = 300;
	}
	cur.numTargets = numTargets;
	for (uint32 ti = 0; ti < numTargets; ti++)
		cur.targets[ti] = allTargets[ti];
	s_pendingValid = true;
	s_pendingTex = target;
	s_pendingEntry = cur;
	return false;
}

void VulkanRenderer::draw_execute(uint32 baseVertex, uint32 baseInstance, uint32 instanceCount, uint32 count, MPTR indexDataMPTR, Latte::LATTE_VGT_DMA_INDEX_TYPE::E_INDEX_TYPE indexType, bool isFirst)
{
	if (m_state.drawSequenceSkip)
	{
		// skipped draw: not counted, but still lets the 5-second statistics report run
		DrawStatsScope skippedScope(false, false);
		LatteGPUState.drawCallCounter++;
		return;
	}
	DrawStatsScope drawStatsScope(LatteGPUState.contextRegister[mmVGT_STRMOUT_EN] != 0);

	// fast clear color as depth
	if (LatteGPUState.contextNew.GetSpecialStateValues()[8] != 0)
	{
		LatteDraw_handleSpecialState8_clearAsDepth();
		LatteGPUState.drawCallCounter++;
		return;
	}
	else if (LatteGPUState.contextNew.GetSpecialStateValues()[5] != 0)
	{
		draw_handleSpecialState5();
		LatteGPUState.drawCallCounter++;
		return;
	}

	const bool claudeSequenceStart = isFirst;
	if (claudeSequenceStart)
	{
		ClaudeMemo::s_seqExecuted = 0;
		ClaudeMemo::s_seqSkipped = 0;
		ClaudeMemo::s_pendingValid = false;
		ClaudeMemo::s_forceFirst = false;
	}
	if (ClaudeMemo::s_forceFirst)
	{
		// a previous draw of this sequence was skipped, so the cached pipeline/descriptor state is stale
		isFirst = true;
		ClaudeMemo::s_forceFirst = false;
	}
	if (GetConfig().vk_reuse_small_passes && draw_claudeMemoCheck(claudeSequenceStart, baseVertex, baseInstance, instanceCount, count, indexDataMPTR, indexType))
	{
		ClaudeMemo::s_seqSkipped++;
		ClaudeMemo::s_forceFirst = true;
		LatteGPUState.drawCallCounter++;
		return;
	}
	ClaudeMemo::s_seqExecuted++;

	// prepare streamout
	m_streamoutState.verticesPerInstance = count;
	LatteStreamout_PrepareDrawcall(count, instanceCount);

	// update uniform vars
	LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
	LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
	LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();

	if (vertexShader)
		uniformData_updateUniformVars(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, vertexShader);
	if (pixelShader)
		uniformData_updateUniformVars(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, pixelShader);
	if (geometryShader)
		uniformData_updateUniformVars(VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY, geometryShader);
	// store where the read pointer should go after command buffer execution
	m_cmdBufferUniformRingbufIndices[m_commandBufferIndex] = m_uniformVarBufferWriteIndex;

	// process index data
	const LattePrimitiveMode primitiveMode = static_cast<LattePrimitiveMode>(LatteGPUState.contextRegister[mmVGT_PRIMITIVE_TYPE]);

	Renderer::INDEX_TYPE hostIndexType;
	uint32 hostIndexCount;
	uint32 indexMin = 0;
	uint32 indexMax = 0;
	Renderer::IndexAllocation indexAllocation;
	LatteIndices_decode(memory_getPointerFromVirtualOffset(indexDataMPTR), indexType, count, primitiveMode, indexMin, indexMax, hostIndexType, hostIndexCount, indexAllocation);
	VKRSynchronizedHeapAllocator::AllocatorReservation* indexReservation = (VKRSynchronizedHeapAllocator::AllocatorReservation*)indexAllocation.rendererInternal;
	// update index binding
	bool isPrevIndexData = false;
	if (hostIndexType != INDEX_TYPE::NONE)
	{
		uint32 indexBufferIndex = indexReservation->bufferIndex;
		uint32 indexBufferOffset = indexReservation->bufferOffset;
		if (m_state.activeIndexBufferOffset != indexBufferOffset || m_state.activeIndexBufferIndex != indexBufferIndex || m_state.activeIndexType != hostIndexType)
		{
			m_state.activeIndexType = hostIndexType;
			m_state.activeIndexBufferOffset = indexBufferOffset;
			m_state.activeIndexBufferIndex = indexBufferIndex;
			VkIndexType vkType;
			if (hostIndexType == INDEX_TYPE::U16)
				vkType = VK_INDEX_TYPE_UINT16;
			else if (hostIndexType == INDEX_TYPE::U32)
				vkType = VK_INDEX_TYPE_UINT32;
			else
				cemu_assert(false);
			vkCmdBindIndexBuffer(m_state.currentCommandBuffer, indexReservation->vkBuffer, indexBufferOffset, vkType);
		}
		else
			isPrevIndexData = true;
	}

	if (m_useHostMemoryForCache)
	{
		// direct memory access (Wii U memory space imported as a Vulkan buffer), update buffer bindings
		draw_updateVertexBuffersDirectAccess();
		LatteDecompilerShader* vertexShader = LatteSHRC_GetActiveVertexShader();
		if (vertexShader)
			draw_updateUniformBuffersDirectAccess(vertexShader, mmSQ_VTX_UNIFORM_BLOCK_START, LatteConst::ShaderType::Vertex);
		LatteDecompilerShader* geometryShader = LatteSHRC_GetActiveGeometryShader();
		if (geometryShader)
			draw_updateUniformBuffersDirectAccess(geometryShader, mmSQ_GS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Geometry);
		LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
		if (pixelShader)
			draw_updateUniformBuffersDirectAccess(pixelShader, mmSQ_PS_UNIFORM_BLOCK_START, LatteConst::ShaderType::Pixel);
	}
	else
	{
		// synchronize vertex and uniform cache and update buffer bindings
		m_bcDrawReads.clear();
		LatteBufferCache_Sync(indexMin + baseVertex, indexMax + baseVertex, baseInstance, instanceCount);
	}

	PipelineInfo* pipeline_info;

	if (!isFirst)
	{
		if (m_state.activePipelineInfo->minimalStateHash != draw_calculateMinimalGraphicsPipelineHash(vertexShader->compatibleFetchShader, LatteGPUState.contextNew))
		{
			// pipeline changed
			pipeline_info = draw_getOrCreateGraphicsPipeline(count);
			m_state.activePipelineInfo = pipeline_info;
		}
		else
		{
			pipeline_info = m_state.activePipelineInfo;
#ifdef CEMU_DEBUG_ASSERT
			auto pipeline_info2 = draw_getOrCreateGraphicsPipeline(count);
			if (pipeline_info != pipeline_info2)
			{
				cemu_assert_debug(false);
			}
#endif
		}
	}
	else
	{
		pipeline_info = draw_getOrCreateGraphicsPipeline(count);
		m_state.activePipelineInfo = pipeline_info;
	}

	auto vkObjPipeline = pipeline_info->m_vkrObjPipeline;
	if (vkObjPipeline->GetPipeline() == VK_NULL_HANDLE)
	{
		// invalid/uninitialized pipeline
		s_drawStats.invalidPipelineCount++;
		m_state.activeVertexDS = nullptr;
		return;
	}


	VkDescriptorSetInfo *vertexDS = nullptr, *pixelDS = nullptr, *geometryDS = nullptr;
	if (!isFirst && m_state.activeVertexDS)
	{
		vertexDS = m_state.activeVertexDS;
		pixelDS = m_state.activePixelDS;
		geometryDS = m_state.activeGeometryDS;
		m_state.descriptorSetsChanged = false;
	}
	else
	{
		draw_prepareDescriptorSets(pipeline_info, vertexDS, pixelDS, geometryDS);
		m_state.activeVertexDS = vertexDS;
		m_state.activePixelDS = pixelDS;
		m_state.activeGeometryDS = geometryDS;
		m_state.descriptorSetsChanged = true;
	}

	draw_setRenderPass();
	ClaudeDiag::NoteDraw();

	if (m_state.currentPipeline != vkObjPipeline->GetPipeline())
	{
		vkCmdBindPipeline(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vkObjPipeline->GetPipeline());
		vkObjPipeline->flagForCurrentCommandBuffer();
		m_state.currentPipeline = vkObjPipeline->GetPipeline();
		// depth bias
		if (pipeline_info->usesDepthBias)
			draw_updateDepthBias(true);
	}
	else
	{
		if (pipeline_info->usesDepthBias)
			draw_updateDepthBias(false);
	}

	// update blend constants
	if (pipeline_info->usesBlendConstants)
		draw_updateVkBlendConstants();

	// update descriptor sets
	uint32_t dynamicOffsets[17 * 2];
	if (vertexDS && pixelDS)
	{
		// update vertex and pixel descriptor set in a single call to vkCmdBindDescriptorSets
		sint32 numDynOffsetsVS;
		sint32 numDynOffsetsPS;
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, numDynOffsetsVS,
			pipeline_info);
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets + numDynOffsetsVS, numDynOffsetsPS,
			pipeline_info);

		VkDescriptorSet dsArray[2];
		dsArray[0] = vertexDS->m_vkObjDescriptorSet->descriptorSet;
		dsArray[1] = pixelDS->m_vkObjDescriptorSet->descriptorSet;

		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
			vkObjPipeline->m_pipelineLayout, 0, 2, dsArray, numDynOffsetsVS + numDynOffsetsPS,
			dynamicOffsets);
	}
	else if (vertexDS)
	{
		sint32 numDynOffsets;
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX, dynamicOffsets, numDynOffsets,
			pipeline_info);
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
			vkObjPipeline->m_pipelineLayout, 0, 1, &vertexDS->m_vkObjDescriptorSet->descriptorSet, numDynOffsets,
			dynamicOffsets);
	}
	else if (pixelDS)
	{
		sint32 numDynOffsets;
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT, dynamicOffsets, numDynOffsets,
			pipeline_info);
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
			vkObjPipeline->m_pipelineLayout, 1, 1, &pixelDS->m_vkObjDescriptorSet->descriptorSet, numDynOffsets,
			dynamicOffsets);
	}
	if (geometryDS)
	{
		sint32 numDynOffsets;
		draw_prepareDynamicOffsetsForDescriptorSet(VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY, dynamicOffsets, numDynOffsets,
			pipeline_info);
		vkCmdBindDescriptorSets(m_state.currentCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
			vkObjPipeline->m_pipelineLayout, 2, 1, &geometryDS->m_vkObjDescriptorSet->descriptorSet, numDynOffsets,
			dynamicOffsets);
	}

	// draw
	if (hostIndexType != INDEX_TYPE::NONE)
		vkCmdDrawIndexed(m_state.currentCommandBuffer, hostIndexCount, instanceCount, 0, baseVertex, baseInstance);
	else
		vkCmdDraw(m_state.currentCommandBuffer, count, instanceCount, baseVertex, baseInstance);

	LatteStreamout_FinishDrawcall(m_useHostMemoryForCache);

	LatteGPUState.drawCallCounter++;
}

// used in place of vertex/uniform caching when direct memory access is possible
void VulkanRenderer::draw_updateVertexBuffersDirectAccess()
{
	LatteFetchShader* parsedFetchShader = LatteSHRC_GetActiveFetchShader();
	if (!parsedFetchShader)
		return;
	for (auto& bufferGroup : parsedFetchShader->bufferGroups)
	{
		uint32 bufferIndex = bufferGroup.attributeBufferIndex;
		uint32 bufferBaseRegisterIndex = mmSQ_VTX_ATTRIBUTE_BLOCK_START + bufferIndex * 7;
		MPTR bufferAddress = LatteGPUState.contextRegister[bufferBaseRegisterIndex + 0];
		uint32 bufferSize = LatteGPUState.contextRegister[bufferBaseRegisterIndex + 1] + 1;
		uint32 bufferStride = (LatteGPUState.contextRegister[bufferBaseRegisterIndex + 2] >> 11) & 0xFFFF;

		if (bufferAddress == MPTR_NULL) [[unlikely]]
		{
			bufferAddress = 0x10000000;
		}
		if (m_state.currentVertexBinding[bufferIndex].offset == bufferAddress)
			continue;
		cemu_assert_debug(bufferAddress < 0x50000000);
		VkBuffer attrBuffer = m_importedMem;
		VkDeviceSize attrOffset = bufferAddress - m_importedMemBaseAddress;
		vkCmdBindVertexBuffers(m_state.currentCommandBuffer, bufferIndex, 1, &attrBuffer, &attrOffset);
	}
}

void VulkanRenderer::draw_updateUniformBuffersDirectAccess(LatteDecompilerShader* shader, const uint32 uniformBufferRegOffset, LatteConst::ShaderType shaderType)
{
	if (shader->uniformMode == LATTE_DECOMPILER_UNIFORM_MODE_FULL_CBANK)
	{
		for(const auto& buf : shader->list_quickBufferList)
		{
			sint32 i = buf.index;
			MPTR physicalAddr = LatteGPUState.contextRegister[uniformBufferRegOffset + i * 7 + 0];
			uint32 uniformSize = LatteGPUState.contextRegister[uniformBufferRegOffset + i * 7 + 1] + 1;

			if (physicalAddr == MPTR_NULL) [[unlikely]]
			{
				cemu_assert_unimplemented();
				continue;
			}
			uniformSize = std::min<uint32>(uniformSize, buf.size);

			cemu_assert_debug(physicalAddr < 0x50000000);

			uint32 bufferIndex = i;
			cemu_assert_debug(bufferIndex < 16);

			switch (shaderType)
			{
			case LatteConst::ShaderType::Vertex:
				dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_VERTEX].uniformBufferOffset[bufferIndex] = physicalAddr - m_importedMemBaseAddress;
				break;
			case LatteConst::ShaderType::Geometry:
				dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_GEOMETRY].uniformBufferOffset[bufferIndex] = physicalAddr - m_importedMemBaseAddress;
				break;
			case LatteConst::ShaderType::Pixel:
				dynamicOffsetInfo.shaderUB[VulkanRendererConst::SHADER_STAGE_INDEX_FRAGMENT].uniformBufferOffset[bufferIndex] = physicalAddr - m_importedMemBaseAddress;
				break;
			default:
				UNREACHABLE;
			}
		}
	}
}

void VulkanRenderer::draw_endSequence()
{
	LatteDecompilerShader* pixelShader = LatteSHRC_GetActivePixelShader();
	// post-drawcall logic
	const bool claudeAllReused = (ClaudeMemo::s_seqSkipped > 0 && ClaudeMemo::s_seqExecuted == 0);
	if (pixelShader && !claudeAllReused)
		LatteRenderTarget_trackUpdates();
	if (ClaudeMemo::s_pendingValid && ClaudeMemo::s_pendingTex)
	{
		for (uint32 ti = 0; ti < ClaudeMemo::s_pendingEntry.numTargets; ti++)
			ClaudeMemo::s_pendingEntry.targetCounters[ti] = ClaudeMemo::s_pendingEntry.targets[ti]->lastWriteEventCounter;
		ClaudeMemo::s_entries[ClaudeMemo::s_pendingTex] = ClaudeMemo::s_pendingEntry;
	}
	ClaudeMemo::s_pendingValid = false;
	ClaudeMemo::s_seqExecuted = 0;
	ClaudeMemo::s_seqSkipped = 0;
	ClaudeMemo::s_forceFirst = false;
	bool hasReadback = LatteTextureReadback_Update();
	m_recordedDrawcalls++;
	if (m_recordedDrawcalls >= m_submitThreshold || hasReadback)
	{
		SubmitCommandBuffer();
	}
}

void VulkanRenderer::debug_genericBarrier()
{
	draw_endRenderPass();

	VkMemoryBarrier memoryBarrier{};
	memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	memoryBarrier.srcAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
		VK_ACCESS_INDEX_READ_BIT |
		VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
		VK_ACCESS_UNIFORM_READ_BIT |
		VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
		VK_ACCESS_SHADER_READ_BIT |
		VK_ACCESS_SHADER_WRITE_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_TRANSFER_READ_BIT |
		VK_ACCESS_TRANSFER_WRITE_BIT |
		VK_ACCESS_HOST_READ_BIT |
		VK_ACCESS_HOST_WRITE_BIT |
		VK_ACCESS_MEMORY_READ_BIT |
		VK_ACCESS_MEMORY_WRITE_BIT;

	memoryBarrier.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
		VK_ACCESS_INDEX_READ_BIT |
		VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
		VK_ACCESS_UNIFORM_READ_BIT |
		VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
		VK_ACCESS_SHADER_READ_BIT |
		VK_ACCESS_SHADER_WRITE_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_TRANSFER_READ_BIT |
		VK_ACCESS_TRANSFER_WRITE_BIT |
		VK_ACCESS_HOST_READ_BIT |
		VK_ACCESS_HOST_WRITE_BIT |
		VK_ACCESS_MEMORY_READ_BIT |
		VK_ACCESS_MEMORY_WRITE_BIT;

	vkCmdPipelineBarrier(m_state.currentCommandBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);
}
