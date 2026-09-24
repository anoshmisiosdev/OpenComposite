#include "stdafx.h"

#if defined(SUPPORT_DX) && defined(SUPPORT_DX12)

#include "dx12compositor.h"

#include <string>

#ifdef _MSC_VER
#include <atlbase.h> // ATL is MSVC-only; this file only uses WRL ComPtr anyway
#endif

#include <DirectXMath.h>
#include <d3dcompiler.h>

#include <d3d12.h>

#include "../Misc/Config.h"
#include "../Misc/xr_ext.h"

#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "d3d12.lib")

using namespace vr;
using namespace std;
using glm::min;

namespace {
void WaitForFence(ID3D12Fence* fence, UINT64 completionValue, HANDLE waitEvent)
{
	if (fence->GetCompletedValue() < completionValue) {
		fence->SetEventOnCompletion(completionValue, waitEvent);
		WaitForSingleObject(waitEvent, INFINITE);
	}
}

// Resamples the submitted eye image from the FOV the app rendered with to the runtime's current FOV (see
// XrAppViewState). Both are planar projections from the same eye, so the mapping is affine per axis.
constexpr char remap_shader_code[] = R"_(
Texture2D srcTex : register(t0);
SamplerState srcSampler : register(s0);

cbuffer Remap : register(b0)
{
	float4 appFromOut; // x: u scale, y: u offset, z: v scale, w: v offset (output UV -> app-image UV)
	float4 srcFromApp; // x: u origin, y: u size, z: v origin, w: v size (app-image UV -> source texture UV, from bounds)
};

struct psIn {
	float4 pos : SV_POSITION;
	float2 uv : TEXCOORD0;
};

psIn vs_main(uint id : SV_VERTEXID)
{
	psIn o;
	o.uv = float2((id << 1) & 2, id & 2);
	o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
	return o;
}

float4 ps_main(psIn i) : SV_TARGET
{
	float2 app = float2(i.uv.x * appFromOut.x + appFromOut.y, i.uv.y * appFromOut.z + appFromOut.w);
	if (any(app < 0) || any(app > 1))
		return float4(0, 0, 0, 1); // outside what the app rendered
	return srcTex.SampleLevel(srcSampler, srcFromApp.xz + app * srcFromApp.yw, 0);
}
)_";

ComPtr<ID3DBlob> CompileRemapShader(const char* entry, const char* target)
{
	ComPtr<ID3DBlob> code, errors;
	if (FAILED(D3DCompile(remap_shader_code, sizeof(remap_shader_code) - 1, "oc_fov_remap", nullptr, nullptr, entry, target,
	        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors))) {
		OOVR_LOGF("D3D12 FOV remap: D3DCompile %s failed: %s", entry, errors ? (const char*)errors->GetBufferPointer() : "?");
		return nullptr;
	}
	return code;
}

bool IsTypeless(DXGI_FORMAT f)
{
	switch (f) {
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
	case DXGI_FORMAT_R16G16B16A16_TYPELESS:
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
		return true;
	default:
		return false;
	}
}
} // namespace

bool DX12Compositor::SetupRemap(DXGI_FORMAT rtvFormat)
{
	if (remapFailed)
		return false;
	if (remapPso && remapRtvFormat == rtvFormat)
		return true;

	if (!remapRootSig) {
		D3D12_ROOT_PARAMETER params[2] = {};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[0].Constants.ShaderRegister = 0;
		params[0].Constants.Num32BitValues = 8;
		params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_DESCRIPTOR_RANGE range = {};
		range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		range.NumDescriptors = 1;
		range.BaseShaderRegister = 0;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[1].DescriptorTable.NumDescriptorRanges = 1;
		params[1].DescriptorTable.pDescriptorRanges = &range;
		params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_STATIC_SAMPLER_DESC sampler = {};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		sampler.ShaderRegister = 0;
		sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
		D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
		rsDesc.NumParameters = 2;
		rsDesc.pParameters = params;
		rsDesc.NumStaticSamplers = 1;
		rsDesc.pStaticSamplers = &sampler;
		ComPtr<ID3DBlob> blob, errors;
		if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors))
		    || FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&remapRootSig)))) {
			OOVR_LOG("D3D12 FOV remap: root signature creation failed");
			remapFailed = true;
			return false;
		}
		remapVs = CompileRemapShader("vs_main", "vs_5_0");
		remapPs = CompileRemapShader("ps_main", "ps_5_0");
		if (!remapVs || !remapPs) {
			remapFailed = true;
			return false;
		}
	}

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pso = {};
	pso.pRootSignature = remapRootSig.Get();
	pso.VS = { remapVs->GetBufferPointer(), remapVs->GetBufferSize() };
	pso.PS = { remapPs->GetBufferPointer(), remapPs->GetBufferSize() };
	pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pso.SampleMask = UINT_MAX;
	pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pso.RasterizerState.DepthClipEnable = TRUE;
	pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pso.NumRenderTargets = 1;
	pso.RTVFormats[0] = rtvFormat;
	pso.SampleDesc.Count = 1;
	remapPso.Reset();
	if (FAILED(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&remapPso)))) {
		OOVR_LOGF("D3D12 FOV remap: pipeline creation failed for format %d", rtvFormat);
		remapFailed = true;
		return false;
	}
	remapRtvFormat = rtvFormat;
	return true;
}

bool DX12Compositor::RemapToRuntimeFov(ID3D12GraphicsCommandList* commandList, const vr::Texture_t* texture,
    const vr::VRTextureBounds_t* bounds, std::optional<XruEye> eye, uint32_t imageIndex)
{
	if (!eye)
		return false;

	XrFovf app, rt;
	{
		std::lock_guard<std::mutex> lock(xr_app_views.mutex);
		if (!xr_app_views.fovValid[*eye] || !xr_app_views.runtimeFovValid[*eye])
			return false;
		app = xr_app_views.fov[*eye];
		rt = xr_app_views.runtimeFov[*eye];
	}
	if (xr_fov_equal(app, rt))
		return false;

	D3D12TextureData_t* input = (D3D12TextureData_t*)texture->handle;
	D3D12_RESOURCE_DESC srcDesc = input->m_pResource->GetDesc();
	if (srcDesc.SampleDesc.Count > 1 || srcDesc.DepthOrArraySize > 1)
		return false;

	// Formats: write raw values when the image is typeless (a UNORM view), otherwise use the swapchain
	// format; read the source with the matching sRGB-ness so a pure copy stays a pure copy
	DxgiFormatInfo info = {};
	if (!GetFormatInfo(srcDesc.Format, info) || info.linear == DXGI_FORMAT_UNKNOWN)
		return false;
	ID3D12Resource* dstImage = imagesHandles[imageIndex].texture;
	D3D12_RESOURCE_DESC dstDesc = dstImage->GetDesc();
	DXGI_FORMAT srvFormat = IsTypeless(srcDesc.Format) ? info.linear : srcDesc.Format;
	bool srvSrgb = srvFormat == info.srgb && info.srgb != DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT rtvFormat;
	if (IsTypeless(dstDesc.Format)) {
		rtvFormat = srvSrgb ? info.srgb : info.linear;
	} else {
		rtvFormat = (DXGI_FORMAT)createInfo.format;
		if (IsTypeless(srcDesc.Format) && rtvFormat == info.srgb)
			srvFormat = info.srgb;
	}

	if (!SetupRemap(rtvFormat))
		return false;

	if (!remapSrvHeap || remapHeapSize < imagesHandles.size()) {
		remapHeapSize = (uint32_t)imagesHandles.size();
		D3D12_DESCRIPTOR_HEAP_DESC hd = {};
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		hd.NumDescriptors = remapHeapSize;
		hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		remapSrvHeap.Reset();
		if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&remapSrvHeap))))
			return false;
		hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
		hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
		remapRtvHeap.Reset();
		if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&remapRtvHeap))))
			return false;
	}

	// One descriptor slot per swapchain image: the fence wait on this image covers its last use
	D3D12_CPU_DESCRIPTOR_HANDLE srv = remapSrvHeap->GetCPUDescriptorHandleForHeapStart();
	srv.ptr += (SIZE_T)imageIndex * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_GPU_DESCRIPTOR_HANDLE srvGpu = remapSrvHeap->GetGPUDescriptorHandleForHeapStart();
	srvGpu.ptr += (UINT64)imageIndex * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_CPU_DESCRIPTOR_HANDLE rtv = remapRtvHeap->GetCPUDescriptorHandleForHeapStart();
	rtv.ptr += (SIZE_T)imageIndex * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

	D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	srvDesc.Format = srvFormat;
	srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvDesc.Texture2D.MipLevels = 1;
	device->CreateShaderResourceView(input->m_pResource, &srvDesc, srv);
	D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
	rtvDesc.Format = rtvFormat;
	rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	device->CreateRenderTargetView(dstImage, &rtvDesc, rtv);

	// Output UV -> tangent in the runtime's FOV -> UV in the app's FOV. v runs top (angleUp) to bottom.
	float rl = tanf(rt.angleLeft), rr = tanf(rt.angleRight), ru = tanf(rt.angleUp), rd = tanf(rt.angleDown);
	float al = tanf(app.angleLeft), ar = tanf(app.angleRight), au = tanf(app.angleUp), ad = tanf(app.angleDown);
	float consts[8];
	consts[0] = (rr - rl) / (ar - al);
	consts[1] = (rl - al) / (ar - al);
	consts[2] = (rd - ru) / (ad - au);
	consts[3] = (ru - au) / (ad - au);
	// App-image UV -> source UV: the eye's bounds (a flip, vMin > vMax, falls out of this)
	consts[4] = bounds ? bounds->uMin : 0.0f;
	consts[5] = bounds ? bounds->uMax - bounds->uMin : 1.0f;
	consts[6] = bounds ? bounds->vMin : 0.0f;
	consts[7] = bounds ? bounds->vMax - bounds->vMin : 1.0f;

	// The swapchain image is already in RENDER_TARGET and the app's texture in PIXEL_SHADER_RESOURCE
	ID3D12DescriptorHeap* heaps[] = { remapSrvHeap.Get() };
	commandList->SetDescriptorHeaps(1, heaps);
	commandList->SetGraphicsRootSignature(remapRootSig.Get());
	commandList->SetPipelineState(remapPso.Get());
	commandList->SetGraphicsRoot32BitConstants(0, 8, consts, 0);
	commandList->SetGraphicsRootDescriptorTable(1, srvGpu);
	D3D12_VIEWPORT vp = { 0, 0, (float)createInfo.width, (float)createInfo.height, 0, 1 };
	D3D12_RECT sc = { 0, 0, (LONG)createInfo.width, (LONG)createInfo.height };
	commandList->RSSetViewports(1, &vp);
	commandList->RSSetScissorRects(1, &sc);
	commandList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
	commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	commandList->DrawInstanced(3, 1, 0, 0);

	static bool logged[2] = {};
	if (!logged[*eye & 1])
		OOVR_LOGF("D3D12 eye %d: resampling from the app's FOV (tan L=%.3f R=%.3f U=%.3f D=%.3f) to the runtime's (tan L=%.3f R=%.3f U=%.3f D=%.3f), "
		          "srv fmt %d rtv fmt %d",
		    (int)*eye, al, ar, au, ad, rl, rr, ru, rd, srvFormat, rtvFormat);
	logged[*eye & 1] = true;
	return true;
}

DX12Compositor::DX12Compositor(D3D12TextureData_t* td)
{
	queue = td->m_pCommandQueue;
	queue->GetDevice(IID_PPV_ARGS(&device));
}

DX12Compositor::~DX12Compositor()
{
	// Make sure the queue is done with our command lists before they go away
	if (queue && !frameFences.empty()) {
		HANDLE idle = CreateEvent(nullptr, FALSE, FALSE, nullptr);
		for (size_t i = 0; i < frameFences.size(); i++) {
			if (frameFences[i])
				WaitForFence(frameFences[i].Get(), fenceValues[i], idle);
		}
		CloseHandle(idle);
	}

	for (auto event : frameFenceEvents) {
		CloseHandle(event);
	}

	// device and queue are ComPtrs and release themselves. Do not call device->Release() here:
	// MinGW's ComPtr::operator-> exposes IUnknown::Release, so that would drop the app's device
	// reference a second time.
}

void DX12Compositor::CheckCreateSwapChain(const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds, bool cube)
{
	XrSwapchainCreateInfo& desc = createInfo;

	auto* src = (D3D12TextureData_t*)texture->handle;

	D3D12_RESOURCE_DESC srcDesc;
	srcDesc = src->m_pResource->GetDesc();

	if (bounds) {
		if (std::fabs(bounds->uMax - bounds->uMin) > 0.1)
			srcDesc.Width = uint32_t(float(srcDesc.Width) * std::fabs(bounds->uMax - bounds->uMin));
		if (std::fabs(bounds->vMax - bounds->vMin) > 0.1)
			srcDesc.Height = uint32_t(float(srcDesc.Height) * std::fabs(bounds->vMax - bounds->vMin));
	}

	if (cube) {
		// LibOVR can only use square cubemaps, while SteamVR can use any shape
		// Note we use CopySubresourceRegion later on, so this won't cause problems with that
		auto min = std::min(static_cast<UINT64>(srcDesc.Height), srcDesc.Width);
		srcDesc.Width = min;
		srcDesc.Height = static_cast<UINT>(min);
	}

	bool usable = chain == NULL ? false : CheckChainCompatible(srcDesc, texture->eColorSpace);

	if (!usable) {
		OOVR_LOG("Generating new swap chain");

		if (bounds)
			OOVR_LOGF("Bounds: uMin %f uMax %f vMin %f vMax %f", bounds->uMin, bounds->uMax, bounds->vMin, bounds->vMax);
		OOVR_LOGF("Texture desc format: %d", srcDesc.Format);
		OOVR_LOGF("Texture desc flags:  %d", srcDesc.Flags);
		OOVR_LOGF("Texture desc width:  %d", srcDesc.Width);
		OOVR_LOGF("Texture desc height: %d", srcDesc.Height);

		// First, delete the old chain if necessary
		if (chain) {
			OOVR_FAILED_XR_ABORT(xrDestroySwapchain(chain));
			chain = XR_NULL_HANDLE;
		}

		// Figure out what format we need to use
		DxgiFormatInfo info = {};
		if (!GetFormatInfo(srcDesc.Format, info)) {
			OOVR_ABORTF("Unknown (by OC) DXGI texture format %d", srcDesc.Format);
		}
		bool useLinearFormat;
		switch (texture->eColorSpace) {
		case vr::ColorSpace_Gamma:
			useLinearFormat = false;
			break;
		case vr::ColorSpace_Linear:
			useLinearFormat = true;
			break;
		default:
			// As per the docs for the auto mode, at eight bits per channel or less it assumes gamma
			// (using such small channels for linear colour would result in significant banding)
			useLinearFormat = info.bpc > 8;
			break;
		}

		DXGI_FORMAT type = useLinearFormat ? info.linear : info.srgb;

		if (type == DXGI_FORMAT_UNKNOWN) {
			OOVR_ABORTF("Invalid DXGI target format found: useLinear=%d type=DXGI_FORMAT_UNKNOWN fmt=%d", useLinearFormat, srcDesc.Format);
		}

		// Set aside the old format for checking later
		createInfoFormat = srcDesc.Format;

		// Make eye render buffer
		desc = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
		// TODO desc.Type = cube ? ovrTexture_Cube : ovrTexture_2D;
		desc.faceCount = cube ? 6 : 1;
		desc.width = static_cast<uint32_t>(srcDesc.Width);
		desc.height = srcDesc.Height;
		desc.format = type;
		// Only mip 0 is copied (and only mip 0 is composited), so don't ask for a mip chain
		desc.mipCount = 1;
		desc.sampleCount = 1;
		desc.arraySize = 1;
		desc.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;

		XrResult result = xrCreateSwapchain(xr_session.get(), &desc, &chain);
		if (!XR_SUCCEEDED(result))
			OOVR_ABORTF("Cannot create DX texture swap chain: err %d", result);

		// Go through the images and retrieve them - this will be used later in Invoke, since OpenXR doesn't
		// have a convenient way to request one specific image.
		uint32_t imageCount;
		OOVR_FAILED_XR_ABORT(xrEnumerateSwapchainImages(chain, 0, &imageCount, nullptr));

		imagesHandles = std::vector<XrSwapchainImageD3D12KHR>(imageCount, { XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR });
		OOVR_FAILED_XR_ABORT(xrEnumerateSwapchainImages(chain,
		    imagesHandles.size(), &imageCount, (XrSwapchainImageBaseHeader*)imagesHandles.data()));

		OOVR_FALSE_ABORT(imageCount == imagesHandles.size());

		for (auto event : frameFenceEvents) {
			CloseHandle(event);
		}

		commandLists.resize(imageCount);
		commandAllocators.resize(imageCount);
		frameFenceEvents.resize(imageCount);
		frameFences.resize(imageCount);
		fenceValues.resize(imageCount);

		for (uint32_t i = 0; i < imageCount; i++) {
			frameFenceEvents[i] = CreateEvent(nullptr, FALSE, FALSE, nullptr);
			fenceValues[i] = 0;
			device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
			    IID_PPV_ARGS(&frameFences[i]));

			device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
			    IID_PPV_ARGS(&commandAllocators[i]));
			device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
			    commandAllocators[i].Get(), nullptr,
			    IID_PPV_ARGS(&commandLists[i]));
			commandLists[i]->Close();
		}
		// TODO do we need to release the images at some point, or does the swapchain do that for us?
	}
}

void DX12Compositor::CopyToSwapchain(const vr::Texture_t* texture, const vr::VRTextureBounds_t* bounds, std::optional<XruEye> eye, vr::EVRSubmitFlags submitFlags)
{
	// TODO: support array textures
	D3D12TextureData_t* input = (D3D12TextureData_t*)texture->handle;

	// OpenXR swap chain doesn't support weird formats like DXGI_FORMAT_BC1_TYPELESS
	D3D12_RESOURCE_DESC srcDesc;
	srcDesc = input->m_pResource->GetDesc();
	if (srcDesc.Format == DXGI_FORMAT_BC1_TYPELESS) {
		if (chain) {
			OOVR_FAILED_XR_ABORT(xrDestroySwapchain(chain));
			chain = XR_NULL_HANDLE;
		}
		return;
	}

	CheckCreateSwapChain(texture, bounds, false);

	// First reserve an image from the swapchain
	XrSwapchainImageAcquireInfo acquireInfo{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
	uint32_t currentIndex = 0;
	OOVR_FAILED_XR_ABORT(xrAcquireSwapchainImage(chain, &acquireInfo, &currentIndex));

	WaitForFence(frameFences[currentIndex].Get(),
	    fenceValues[currentIndex], frameFenceEvents[currentIndex]);

	commandAllocators[currentIndex]->Reset();
	auto commandList = commandLists[currentIndex].Get();
	commandList->Reset(commandAllocators[currentIndex].Get(), nullptr);

	// Wait until the swapchain is ready - this makes sure the compositor isn't writing to it
	// We don't have to pass in currentIndex since it uses the oldest acquired-but-not-waited-on
	// image, so we should be careful with concurrency here.
	// XR_TIMEOUT_EXPIRED is considered successful but swapchain still can't be used so need to handle that
	XrSwapchainImageWaitInfo waitInfo{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
	waitInfo.timeout = 500000000; // time out in nano seconds - 500ms
	XrResult res;
	OOVR_FAILED_XR_ABORT(res = xrWaitSwapchainImage(chain, &waitInfo));

	if (res == XR_TIMEOUT_EXPIRED)
		OOVR_ABORTF("xrWaitSwapchainImage timeout");

	// Copy the eye's region of the source into the swapchain image, which was sized to that region in
	// CheckCreateSwapChain. CopyResource can't be used: it needs identical sizes, so a game that submits one
	// double-wide texture with per-eye bounds got nothing copied at all.
	UINT left = 0, top = 0;
	if (bounds) {
		left = (UINT)(std::min(bounds->uMin, bounds->uMax) * (float)srcDesc.Width + 0.5f);
		top = (UINT)(std::min(bounds->vMin, bounds->vMax) * (float)srcDesc.Height + 0.5f);
		if (bounds->vMin > bounds->vMax) {
			static bool warned = false;
			if (!warned)
				OOVR_LOG("D3D12 submit requests a vertical flip (vMin > vMax), which a copy can't do; submitting unflipped");
			warned = true;
		}
	}
	D3D12_BOX sourceRegion;
	sourceRegion.left = std::min<UINT>(left, (UINT)srcDesc.Width - createInfo.width);
	sourceRegion.top = std::min<UINT>(top, srcDesc.Height - createInfo.height);
	sourceRegion.right = sourceRegion.left + createInfo.width;
	sourceRegion.bottom = sourceRegion.top + createInfo.height;
	sourceRegion.front = 0;
	sourceRegion.back = 1;

	ID3D12Resource* dstImage = imagesHandles[currentIndex].texture;
	const bool resolve = srcDesc.SampleDesc.Count > 1;

	lastCopyRemappedFov = RemapToRuntimeFov(commandList, texture, bounds, eye, currentIndex);
	if (!lastCopyRemappedFov) {

	// Swapchain images are in RENDER_TARGET when acquired and must be back in it on release
	// (XR_KHR_D3D12_enable). OpenVR D3D12 apps hand over textures in PIXEL_SHADER_RESOURCE (as hellovr_dx12
	// does), and get them back in that state.
	const D3D12_RESOURCE_STATES srcState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	const D3D12_RESOURCE_STATES dstCopyState = resolve ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST;
	const D3D12_RESOURCE_STATES srcCopyState = resolve ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;

	D3D12_RESOURCE_BARRIER barriers[2] = {};
	barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barriers[0].Transition.pResource = dstImage;
	barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
	barriers[0].Transition.StateAfter = dstCopyState;
	barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barriers[1].Transition.pResource = input->m_pResource;
	barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barriers[1].Transition.StateBefore = srcState;
	barriers[1].Transition.StateAfter = srcCopyState;
	commandList->ResourceBarrier(2, barriers);

	if (resolve) {
		// An MSAA eye texture: resolve it (the swapchain is single-sampled). A region resolve would need
		// ID3D12GraphicsCommandList1, so only a whole-texture resolve is done
		if (sourceRegion.left != 0 || sourceRegion.top != 0 || createInfo.width != srcDesc.Width || createInfo.height != srcDesc.Height) {
			OOVR_SOFT_ABORT("D3D12 submit of a multisampled texture with sub-rect bounds is not supported");
		} else {
			commandList->ResolveSubresource(dstImage, 0, input->m_pResource, 0, (DXGI_FORMAT)createInfo.format);
		}
	} else {
		D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
		dstLoc.pResource = dstImage;
		dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dstLoc.SubresourceIndex = 0;
		D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
		srcLoc.pResource = input->m_pResource;
		srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		srcLoc.SubresourceIndex = 0;
		commandList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, &sourceRegion);
	}

	for (auto& b : barriers)
		std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
	commandList->ResourceBarrier(2, barriers);
	}

	commandList->Close();
	ID3D12CommandList* set[] = { commandList };
	queue->ExecuteCommandLists(1, set);

	// Release the swapchain - OpenXR will use the last-released image in a swapchain
	XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
	OOVR_FAILED_XR_ABORT(xrReleaseSwapchainImage(chain, &releaseInfo));

	const auto fenceValue = currentFenceValue;
	queue->Signal(frameFences[currentIndex].Get(), fenceValue);
	fenceValues[currentIndex] = fenceValue;
	++currentFenceValue;
}

void DX12Compositor::InvokeCubemap(const vr::Texture_t* textures)
{
	CheckCreateSwapChain(&textures[0], nullptr, true);

	OOVR_SOFT_ABORT("TODO cubemap");
}

bool DX12Compositor::CheckChainCompatible(D3D12_RESOURCE_DESC& inputDesc, vr::EColorSpace colourSpace)
{
	bool usable = true;
#define FAIL(name)                             \
	do {                                       \
		usable = false;                        \
		OOVR_LOG("Resource mismatch: " #name); \
	} while (0);
#define CHECK(name, chainName)                  \
	if (inputDesc.name != createInfo.chainName) \
		FAIL(name);

	CHECK(Width, width)
	CHECK(Height, height)

	if (inputDesc.Format != createInfoFormat) {
		FAIL("Format");
	}

	// CHECK_ADV(SampleDesc.Count, SampleCount);
	// CHECK_ADV(SampleDesc.Quality);
#undef CHECK
#undef FAIL

	return usable;
}

bool DX12Compositor::GetFormatInfo(DXGI_FORMAT format, DX12Compositor::DxgiFormatInfo& out)
{
#define DEF_FMT_BASE(typeless, linear, srgb, bpp, bpc, channels)            \
	{                                                                       \
		out = DxgiFormatInfo{ srgb, linear, typeless, bpp, bpc, channels }; \
		return true;                                                        \
	}

#define DEF_FMT_NOSRGB(name, bpp, bpc, channels) \
	case name##_TYPELESS:                        \
	case name##_UNORM:                           \
		DEF_FMT_BASE(name##_TYPELESS, name##_UNORM, DXGI_FORMAT_UNKNOWN, bpp, bpc, channels)

#define DEF_FMT(name, bpp, bpc, channels) \
	case name##_TYPELESS:                 \
	case name##_UNORM:                    \
	case name##_UNORM_SRGB:               \
		DEF_FMT_BASE(name##_TYPELESS, name##_UNORM, name##_UNORM_SRGB, bpp, bpc, channels)

#define DEF_FMT_UNORM(linear, bpp, bpc, channels) \
	case linear:                                  \
		DEF_FMT_BASE(DXGI_FORMAT_UNKNOWN, linear, DXGI_FORMAT_UNKNOWN, bpp, bpc, channels)

	// Note that this *should* have pretty much all the types we'll ever see in games
	// Filtering out the non-typeless and non-unorm/srgb types, this is all we're left with
	// (note that types that are only typeless and don't have unorm/srgb variants are dropped too)
	switch (format) {
		// The relatively traditional 8bpp 32-bit types
		DEF_FMT(DXGI_FORMAT_R8G8B8A8, 32, 8, 4)
		DEF_FMT(DXGI_FORMAT_B8G8R8A8, 32, 8, 4)
		DEF_FMT(DXGI_FORMAT_B8G8R8X8, 32, 8, 3)

		// Some larger linear-only types
		DEF_FMT_NOSRGB(DXGI_FORMAT_R16G16B16A16, 64, 16, 4)
		DEF_FMT_NOSRGB(DXGI_FORMAT_R10G10B10A2, 32, 10, 4)

		// A jumble of other weird types
		DEF_FMT_UNORM(DXGI_FORMAT_B5G6R5_UNORM, 16, 5, 3)
		DEF_FMT_UNORM(DXGI_FORMAT_B5G5R5A1_UNORM, 16, 5, 4)
		DEF_FMT_UNORM(DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM, 32, 10, 4)
		DEF_FMT_UNORM(DXGI_FORMAT_B4G4R4A4_UNORM, 16, 4, 4)
		DEF_FMT(DXGI_FORMAT_BC1, 64, 16, 4)

	default:
		// Unknown type
		return false;
	}

#undef DEF_FMT
#undef DEF_FMT_NOSRGB
#undef DEF_FMT_BASE
#undef DEF_FMT_UNORM
}

#endif
