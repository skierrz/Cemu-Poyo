#pragma once
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanRenderer.h"
#include "Cafe/HW/Latte/Renderer/Vulkan/VulkanPipelineLibraryCache.h"
#include "VKRBase.h"

#include <array>
#include <memory>

class PipelineCompiler : public VKRMoveableRefCounter
{
private:
	// helper functions
	VkFormat GetVertexFormat(Latte::E_HWFMT format);
	bool ConsumesBlendConstants(VkBlendFactor blendFactor);

	void CreateDescriptorSetLayout(VulkanRenderer* vkRenderer, LatteDecompilerShader* shader, VkDescriptorSetLayout& layout, PipelineInfo* vkrPipelineInfo, VulkanGpl::DescriptorSetLayoutKey* outDslKey = nullptr);
	bool TryCompileWithGpl(bool forceCompile, bool isRenderThread, bool showInOverlay, bool& handledByGpl);

private:

	/* shader stages (requires compiled shader) */

	RendererShaderVk* m_rectEmulationGS{};

	bool InitShaderStages(VulkanRenderer* vkRenderer, RendererShaderVk* vkVertexShader, RendererShaderVk* vkPixelShader, RendererShaderVk* vkGeometryShader);

	/* vertex input state */

	void InitVertexInputState(const LatteContextRegister& latteRegister, LatteDecompilerShader* vertexShader, LatteFetchShader* fetchShader);
	void InitInputAssemblyState(const Latte::LATTE_VGT_PRIMITIVE_TYPE::E_PRIMITIVE_TYPE primitiveMode);
	void InitViewportState();
	void InitRasterizerState(const LatteContextRegister& latteRegister, VulkanRenderer* vkRenderer, bool isPrimitiveRect, bool& usesDepthBias);
	void InitBlendState(const LatteContextRegister& latteRegister, PipelineInfo* pipelineInfo, bool& usesBlendConstants, VKRObjectRenderPass* renderPassObj);
	void InitDescriptorSetLayouts(VulkanRenderer* vkRenderer, PipelineInfo* vkrPipelineInfo, LatteDecompilerShader* vertexShader, LatteDecompilerShader* pixelShader, LatteDecompilerShader* geometryShader);
	void InitDepthStencilState(const LatteContextRegister& latteRegister);
	void InitDynamicState(PipelineInfo* pipelineInfo, bool usesBlendConstants, bool usesDepthBias);

public:
	PipelineCompiler();
	~PipelineCompiler();

	VKRObjectPipeline* m_vkrObjPipeline{};
	LatteFetchShader* m_fetchShader{};
	RendererShaderVk* m_vkVertexShader{};
	RendererShaderVk* m_vkPixelShader{};
	RendererShaderVk* m_vkGeometryShader{};

	bool InitFromCurrentGPUState(PipelineInfo* pipelineInfo, const LatteContextRegister& latteRegister, VKRObjectRenderPass* renderPassObj, bool requireRobustBufferAccess);
	void TrackAsCached(uint64 baseHash, uint64 pipelineStateHash); // stores pipeline to permanent cache if not yet cached. Must be called synchronously from render thread due to dependency on GPU state

	static bool CalcRobustBufferAccessRequirement(LatteDecompilerShader* vertexShader, LatteDecompilerShader* pixelShader, LatteDecompilerShader* geometryShader);

	// API for thread pool
	static void CompileThreadPool_Start();
	static void CompileThreadPool_Stop();
	static void CompileThreadPool_QueueCompilation(PipelineCompiler* v);
	static void CompileThreadPool_QueueLtoOptimization(PipelineCompiler* v);

	bool NeedsBackgroundLto() const noexcept { return m_needsBackgroundLto; }
	void CompileLtoOptimization();

	VkPipelineLayout m_pipelineLayout{ VK_NULL_HANDLE };
	VKRObjectRenderPass* m_renderPassObj{};
	bool m_requestRobustBufferAccess{false};

	/* shader stages */
	std::vector<VkPipelineShaderStageCreateInfo> shaderStages;

	/* vertex attribute description */
	std::vector<VkVertexInputAttributeDescription> vertexInputAttributeDescription;
	std::vector<VkVertexInputBindingDescription> vertexInputBindingDescription;
	VkPipelineVertexInputStateCreateInfo vertexInputInfo{};
	std::vector<VkVertexInputBindingDivisorDescriptionKHR> m_vertexInputBindingDivisors;
	VkPipelineVertexInputDivisorStateCreateInfoKHR m_vertexInputDivisorState{};

	/* input assembly state */
	VkPipelineInputAssemblyStateCreateInfo inputAssembly{};

	/* viewport state */
	VkPipelineViewportStateCreateInfo viewportState{};

	/* rasterizer state */
	VkPipelineRasterizationStateCreateInfo rasterizer{};
	VkPipelineRasterizationDepthClipStateCreateInfoEXT rasterizerExt{};
	VkPipelineMultisampleStateCreateInfo multisampling{};

	/* blend state */
	std::array<VkPipelineColorBlendAttachmentState, 8> colorBlendAttachments{};
	VkPipelineColorBlendStateCreateInfo colorBlending{};

	/* descriptor set layouts */
	VkDescriptorSetLayout descriptorSetLayout[3]{ VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
	sint32 descriptorSetLayoutCount = 0;

	/* depth stencil state */
	VkPipelineDepthStencilStateCreateInfo depthStencilState{};

	/* dynamic state */
	std::vector<VkDynamicState> dynamicStates = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynamicState = {};

	// returns true if the shader was compiled (even if errors occurred)
	bool Compile(bool forceCompile, bool isRenderThread, bool showInOverlay);

private:
	VulkanGpl::DescriptorSetLayoutKey m_vertexDslKey{};
	VulkanGpl::DescriptorSetLayoutKey m_pixelDslKey{};
	VulkanGpl::DescriptorSetLayoutKey m_geometryDslKey{};
	bool m_hasVertexDsl{ false };
	bool m_hasPixelDsl{ false };
	bool m_hasGeometryDsl{ false };
	bool m_usesDepthBias{ false };
	bool m_usesBlendConstants{ false };
	bool m_preRastRobust{ false };
	bool m_fragRobust{ false };
	bool m_needsBackgroundLto{ false };

	std::array<std::shared_ptr<GplLibraryHandle>, 4> m_gplLibraries{};
	uint32_t m_gplLibraryCount{ 0 };
	std::shared_ptr<GplRenderPassHandle> m_gplRenderPass{};
};
