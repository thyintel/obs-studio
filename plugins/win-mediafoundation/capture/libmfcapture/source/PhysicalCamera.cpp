/*

This is provided under a dual MIT/GPLv2+ license.  When using or
redistributing this, you may do so under either license.

GPL LICENSE SUMMARY

Copyright(c) 2025 Intel Corporation.

This program is free software; you can redistribute it and/or modify
it under the terms the GNU General Public License as published by the Free
Software Foundation; either version 2 of the License, or (at your option)
any later version.

This program is distributed in the hope that it will be useful, but
WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
General Public License for more details.

Contact Information:

Thy-Lan Gale, thy-lan.gale@intel.com
5000 W Chandler Blvd, Chandler, AZ 85226

MIT License

Copyright (c) 2025 Microsoft Corporation.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE
*/

#include "PhysicalCamera.hpp"
#include "VideoBufferLock.cpp"
#include <d3d11.h>
#include <mfvirtualcamera.h>

constexpr double kTimeUnitsPerSecond = 10000000.0;

extern void ControlNotification(WS_CONTROL_TYPE type, WS_CONTROL_VALUE value, void *pUserData);

PhysicalCamera::~PhysicalCamera()
{
	printf("%s, Begin\n", __FUNCSIG__);
	Uninitialize();
	printf("%s, End\n", __FUNCSIG__);
}

HRESULT __stdcall PhysicalCamera::QueryInterface(REFIID iid, void **ppv)
{
	if (iid == IID_IUnknown) {
		*ppv = static_cast<IUnknown *>(this);
	} else if (iid == IID_IMFSourceReaderCallback) {
		*ppv = static_cast<IMFSourceReaderCallback *>(this);
	} else {
		*ppv = NULL;
		return E_NOINTERFACE;
	}
	reinterpret_cast<IUnknown *>(*ppv)->AddRef();
	return S_OK;
}

ULONG __stdcall PhysicalCamera::AddRef()
{
	return InterlockedIncrement(&m_cRef);
}

ULONG __stdcall PhysicalCamera::Release()
{
	if (InterlockedDecrement(&m_cRef) == 0) {
		delete this;
		return 0;
	}
	return m_cRef;
}

/*
*  Creates source reader and enables HW decode
*/
HRESULT
PhysicalCamera::CreateSourceReader(IMFMediaSource *pSource, IMFDXGIDeviceManager *pDxgiDevIManager,
				   IMFSourceReader **ppSourceReader)
{
	printf("%s, Begin\n", __FUNCSIG__);
	HRESULT hr = S_OK;

	if (!pSource) {
		return E_INVALIDARG;
	}

	// Create attributes for source reader creation
	UINT32 cInitialSize = 5;

	wil::com_ptr_nothrow<IMFAttributes> spAttributes;
	RETURN_IF_FAILED(MFCreateAttributes(&spAttributes, cInitialSize));

	if (pDxgiDevIManager) {
		RETURN_IF_FAILED(spAttributes->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, pDxgiDevIManager));
		RETURN_IF_FAILED(spAttributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE));
	}

	RETURN_IF_FAILED(spAttributes->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE));
	RETURN_IF_FAILED(spAttributes->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE));
	RETURN_IF_FAILED(spAttributes->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, this));

	// Create source reader
	RETURN_IF_FAILED(MFCreateSourceReaderFromMediaSource(pSource, spAttributes.get(), ppSourceReader));

	printf("%s, End\n", __FUNCSIG__);
	return hr;
}

HRESULT PhysicalCamera::Initialize(LPCWSTR pwszSymLink)
{
	printf("%s, Begin\n", __FUNCSIG__);
	printf("%s, %ws\n", __FUNCSIG__, pwszSymLink);

	HRESULT hr = S_OK;
	winrt::slim_lock_guard lock(m_Lock);

	// Create physical camera source
	wil::com_ptr_nothrow<IMFAttributes> spDeviceAttributes;
	RETURN_IF_FAILED(MFCreateAttributes(&spDeviceAttributes, 3));
	RETURN_IF_FAILED(spDeviceAttributes->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
						     MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID));
	RETURN_IF_FAILED(
		spDeviceAttributes->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, pwszSymLink));

	RETURN_IF_FAILED(MFCreateDeviceSource(spDeviceAttributes.get(), &m_spDevSource));

	wil::com_ptr_nothrow<IMFGetService> spGetService = nullptr;
	RETURN_IF_FAILED(m_spDevSource->QueryInterface(&spGetService));
	RETURN_IF_FAILED(spGetService->GetService(GUID_NULL, IID_PPV_ARGS(&m_spExtController)));

	m_pDevCtrlNotify = new DeviceControlChangeListener();
	if (!m_pDevCtrlNotify) {
		return E_OUTOFMEMORY;
	}

	hr = m_pDevCtrlNotify->Start(pwszSymLink, m_spExtController.get());
	if (FAILED(hr)) {
		delete m_pDevCtrlNotify;
		return hr;
	}

	m_wsSymbolicName = pwszSymLink;

	printf("%s, End\n", __FUNCSIG__);

	return hr;
}

HRESULT PhysicalCamera::Uninitialize()
{
	printf("%s, Begin\n", __FUNCSIG__);

	Stop();
	{
		winrt::slim_lock_guard lock(m_Lock);

		if (m_pDevCtrlNotify) {
			m_pDevCtrlNotify->Stop();
			m_pDevCtrlNotify->Release();
			m_pDevCtrlNotify = nullptr;
		}
		m_spSourceReader = nullptr;
		if (m_spDevSource.get() != nullptr) {
			m_spDevSource->Shutdown();
		}
		m_spDevSource = nullptr;
		m_spDxgiDevManager = nullptr;
		m_spExtController = nullptr;
	}

	printf("%s, End\n", __FUNCSIG__);
	return S_OK;
}

HRESULT PhysicalCamera::SetD3dManager(IMFDXGIDeviceManager *pD3dManager)
{
	if (!pD3dManager) {
		return E_INVALIDARG;
	}

	HRESULT hr = S_OK;
	winrt::slim_lock_guard lock(m_Lock);

	m_spDxgiDevManager = nullptr;
	m_spDxgiDevManager = pD3dManager;

	return hr;
}

HRESULT PhysicalCamera::Prepare()
{
	printf("%s, Begin\n", __FUNCSIG__);

	winrt::slim_lock_guard lock(m_Lock);
	m_spSourceReader = nullptr;
	RETURN_IF_FAILED(CreateSourceReader(m_spDevSource.get(), m_spDxgiDevManager.get(), &m_spSourceReader));

	printf("%s, End\n", __FUNCSIG__);
	return S_OK;
}

HRESULT PhysicalCamera::Start(DWORD dwPhyStrmIndex, MF_VideoDataCallback cb, void *pUserData)
{
	printf("%s, Begin\n", __FUNCSIG__);

	HRESULT hr = S_OK;
	winrt::slim_lock_guard lock(m_Lock);

	if (!m_spSourceReader) {
		return E_POINTER;
	}

	// SetOutputResolution was not called
	if (!m_uiWidth || !m_uiHeight) {
		return E_UNEXPECTED;
	}

	m_cbVideoData = cb;
	m_pUserData = pUserData;

	hr = m_spSourceReader->ReadSample(dwPhyStrmIndex, // (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
					  0, NULL, NULL, NULL, NULL);

	if (FAILED(hr)) {
		m_spDevSource->Shutdown();
	} else {
		hr = m_spSourceReader->SetStreamSelection(dwPhyStrmIndex, TRUE);
	}

	printf("%s, End\n", __FUNCSIG__);
	return hr;
}

HRESULT PhysicalCamera::Stop()
{
	printf("%s, Begin\n", __FUNCSIG__);
	HRESULT hr = S_OK;

	SaveSettingsToDefault();

	{
		winrt::slim_lock_guard lock(m_Lock);

		m_spSourceReader = nullptr;
		m_cbVideoData = nullptr;
		m_pUserData = nullptr;

		m_uiWidth = 0;
		m_uiHeight = 0;
		m_lDefaultStride = 0;
		m_fmt = MF_COLOR_FORMAT_UNKNOWN;
		m_videoFormat = MF_VIDEO_FORMAT_UNKNOWN;
		m_fullRange = false;

		if (m_pSegMaskBuf) {
			delete[] m_pSegMaskBuf;
		}
		m_pSegMaskBuf = nullptr;
		m_uiSegMaskBufSize = 0;
	}

	printf("%s, End\n", __FUNCSIG__);
	return hr;
}

HRESULT PhysicalCamera::CreateInstance(PhysicalCamera **ppPhysicalCamera)
{
	if (!ppPhysicalCamera) {
		return E_POINTER;
	}

	*ppPhysicalCamera = nullptr;
	PhysicalCamera *pPhysicalCamera = new (std::nothrow) PhysicalCamera;
	if (!pPhysicalCamera) {
		return E_OUTOFMEMORY;
	}

	*ppPhysicalCamera = pPhysicalCamera;

	return S_OK;
}

void resizeBilinearAlpha(BYTE *mask, int w, int h, BYTE *destScanline0, LONG destStride, int w2, int h2)
{
	int A, B, C, D, x, y, index, gray;
	float x_ratio = ((float)(w - 1)) / w2;
	float y_ratio = ((float)(h - 1)) / h2;
	float x_diff, y_diff;
	for (int i = 0; i < h2; i++) {
		DWORD *dest = reinterpret_cast<DWORD *>(destScanline0 + static_cast<ptrdiff_t>(i) * destStride);
		for (int j = 0; j < w2; j++) {
			x = (int)(x_ratio * j);
			y = (int)(y_ratio * i);
			x_diff = (x_ratio * j) - x;
			y_diff = (y_ratio * i) - y;
			index = y * w + x;

			// range is 0 to 255 thus bitwise AND with 0xff
			A = mask[index] & 0xff;
			B = mask[index + 1] & 0xff;
			C = mask[index + w] & 0xff;
			D = mask[index + w + 1] & 0xff;

			// Y = A(1-w)(1-h) + B(w)(1-h) + C(h)(1-w) + Dwh
			gray = static_cast<int>(A * (1 - x_diff) * (1 - y_diff) + B * (x_diff) * (1 - y_diff) +
						C * (y_diff) * (1 - x_diff) + D * (x_diff * y_diff));

			BYTE *destbyte = reinterpret_cast<BYTE *>(&dest[j]);
			destbyte[3] = gray;
		}
	}
}

HRESULT PhysicalCamera::FillSegMask(IMFSample *pSample)
{
	if (!pSample) {
		return E_POINTER;
	}

	wil::com_ptr_nothrow<IMFAttributes> spMetadataAttri = nullptr;
	RETURN_IF_FAILED(pSample->GetUnknown(MFSampleExtension_CaptureMetadata, IID_PPV_ARGS(&spMetadataAttri)));

	UINT32 cbBlobSize;
	RETURN_IF_FAILED(spMetadataAttri->GetBlobSize(MF_CAPTURE_METADATA_FRAME_BACKGROUND_MASK, &cbBlobSize));

	if (m_uiSegMaskBufSize < cbBlobSize) {
		if (m_pSegMaskBuf) {
			delete[] m_pSegMaskBuf;
			m_pSegMaskBuf = nullptr;
		}
	}

	if (!m_pSegMaskBuf) {
		m_pSegMaskBuf = new BYTE[cbBlobSize];
		if (!m_pSegMaskBuf) {
			return E_OUTOFMEMORY;
		}
		m_uiSegMaskBufSize = cbBlobSize;
	}

	UINT32 cbBlobSizeReal = 0;
	RETURN_IF_FAILED(spMetadataAttri->GetBlob(MF_CAPTURE_METADATA_FRAME_BACKGROUND_MASK, m_pSegMaskBuf, cbBlobSize,
						  &cbBlobSizeReal));

	// The mask resolution comes from the driver. Check it against the blob, and resizeBilinearAlpha
	// needs at least 2x2.
	const size_t cbHeader = offsetof(KSCAMERA_METADATA_BACKGROUNDSEGMENTATIONMASK, MaskData);
	if (cbBlobSizeReal < cbHeader) {
		return E_UNEXPECTED;
	}

	auto *mask = reinterpret_cast<KSCAMERA_METADATA_BACKGROUNDSEGMENTATIONMASK *>(m_pSegMaskBuf);
	LONG cx = mask->MaskResolution.cx;
	LONG cy = mask->MaskResolution.cy;
	if (cx < 2 || cy < 2 || static_cast<UINT64>(cx) * cy > cbBlobSizeReal - cbHeader) {
		return E_UNEXPECTED;
	}

	return S_OK;
}

HRESULT PhysicalCamera::FillAlphaWithSegMask(BYTE *pbScanline0, LONG lStride)
{
	KSCAMERA_METADATA_BACKGROUNDSEGMENTATIONMASK *mask =
		(KSCAMERA_METADATA_BACKGROUNDSEGMENTATIONMASK *)m_pSegMaskBuf;

	if (!mask) {
		return E_FAIL;
	}

	resizeBilinearAlpha(mask->MaskData, mask->MaskResolution.cx, mask->MaskResolution.cy, pbScanline0, lStride,
			    m_uiWidth, m_uiHeight);

	return S_OK;
}

// Fills the frame planes and returns false if the locked buffer is too small for the current format.
bool PhysicalCamera::GetFramePlanes(BYTE *pbScanline0, LONG lStride, BYTE *pbBufferStart, DWORD cbBufferLength,
				    MF_VideoFrame &frame)
{
	const INT64 width = m_uiWidth;
	const INT64 height = m_uiHeight;
	const INT64 length = cbBufferLength;
	INT64 linesize = abs(static_cast<INT64>(lStride));
	INT64 offset = pbScanline0 - pbBufferStart;

	frame.width = m_uiWidth;
	frame.height = m_uiHeight;
	frame.format = m_fmt;
	frame.fullRange = m_fullRange;

	if (m_fmt == MF_COLOR_FORMAT_ARGB || m_fmt == MF_COLOR_FORMAT_XRGB) {
		// Bottom-up RGB has a negative stride and scan line 0 at the end of the buffer.
		// OBS takes a positive linesize, so pass the lowest row and flip instead.
		if (lStride < 0) {
			offset -= linesize * (height - 1);
		}
		if (linesize < width * 4 || offset < 0 || offset + linesize * height > length) {
			return false;
		}

		frame.data[0] = pbBufferStart + offset;
		frame.linesize[0] = static_cast<UINT32>(linesize);
		frame.flip = lStride < 0;
		return true;
	}

	// YUV is always top-down.
	if (lStride <= 0 || offset < 0 || offset >= length) {
		return false;
	}

	if (m_fmt == MF_COLOR_FORMAT_YUY2) {
		if (linesize < width * 2 || offset + linesize * height > length) {
			return false;
		}
		frame.data[0] = pbScanline0;
		frame.linesize[0] = static_cast<UINT32>(linesize);
		return true;
	}

	// Planar formats. Some drivers pad the luma plane, so derive its height from the buffer size.
	const INT64 minLinesize = m_fmt == MF_COLOR_FORMAT_P010 ? width * 2 : width;
	const INT64 rows = (length - offset) / linesize;
	const INT64 lumaRows = rows * 2 / 3;
	if (linesize < minLinesize || lumaRows < height) {
		return false;
	}

	frame.data[0] = pbScanline0;
	frame.linesize[0] = static_cast<UINT32>(linesize);

	if (m_fmt == MF_COLOR_FORMAT_I420) {
		const INT64 chromaLinesize = linesize / 2;
		const INT64 chromaPlaneSize = chromaLinesize * (lumaRows / 2);
		if (offset + linesize * lumaRows + chromaPlaneSize * 2 > length) {
			return false;
		}
		frame.data[1] = pbScanline0 + linesize * lumaRows;
		frame.data[2] = frame.data[1] + chromaPlaneSize;
		frame.linesize[1] = static_cast<UINT32>(chromaLinesize);
		frame.linesize[2] = static_cast<UINT32>(chromaLinesize);
		return true;
	}

	if (m_fmt == MF_COLOR_FORMAT_NV12 || m_fmt == MF_COLOR_FORMAT_P010) {
		if (offset + linesize * (lumaRows + height / 2) > length) {
			return false;
		}
		frame.data[1] = pbScanline0 + linesize * lumaRows;
		frame.linesize[1] = static_cast<UINT32>(linesize);
		return true;
	}

	return false;
}

HRESULT PhysicalCamera::OnReadSample(HRESULT hrStatus, DWORD dwPhyStrmIndex, DWORD dwStreamFlags, LONGLONG llTimestamp,
				     IMFSample *pSample // Can be NULL
)
{
	HRESULT hr = S_OK;
	winrt::slim_lock_guard lock(m_Lock);

	if (FAILED(hrStatus)) {
		hr = hrStatus;
	}

	if (SUCCEEDED(hr)) {

		bool bHasMask = SUCCEEDED(FillSegMask(pSample));
		if (!bHasMask) {
			printf("#");
		}

		if (pSample && m_cbVideoData && m_uiWidth && m_uiHeight) {

			wil::com_ptr_nothrow<IMFMediaBuffer> spBuffer = nullptr;
			RETURN_IF_FAILED(pSample->GetBufferByIndex(0, &spBuffer));

			VideoBufferLock buffer(spBuffer.get());

			LONG lStride = 0;
			BYTE *pbScanline0 = nullptr;
			BYTE *pbBufferStart = nullptr;
			DWORD cbBufferLength = 0;

			RETURN_IF_FAILED(buffer.LockBuffer(m_lDefaultStride, m_uiHeight, &pbScanline0, &lStride,
							   &pbBufferStart, &cbBufferLength));

			MF_VideoFrame frame = {};
			if (GetFramePlanes(pbScanline0, lStride, pbBufferStart, cbBufferLength, frame)) {
				if (bHasMask && m_transparent && m_fmt == MF_COLOR_FORMAT_ARGB) {
					FillAlphaWithSegMask(pbScanline0, lStride);
				}

				m_cbVideoData(&frame, llTimestamp, m_pUserData);
			}
		}
	}

	// Request the next frame.
	if (SUCCEEDED(hr)) {
		if (m_spSourceReader) {
			hr = m_spSourceReader->ReadSample(dwPhyStrmIndex, // (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
							  0,
							  NULL, // actual
							  NULL, // flags
							  NULL, // timestamp
							  NULL  // sample
			);
		}
	}

	return hr;
}

HRESULT
PhysicalCamera::GetPhysicalCameras(std::vector<CameraInformation> &cameras)
{
	HRESULT hr = S_OK;
	UINT32 uiDeviceCount = 0;
	IMFActivate **ppDevices = nullptr;

	UINT32 cch = 0;
	wchar_t *wszSymbolicLink = NULL;
	wchar_t *wszFriendlyName = NULL;

	wil::com_ptr_nothrow<IMFAttributes> spAttributes = nullptr;
	RETURN_IF_FAILED(MFCreateAttributes(&spAttributes, 1));
	RETURN_IF_FAILED(spAttributes->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
					       MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID));

	RETURN_IF_FAILED(MFEnumDeviceSources(spAttributes.get(), &ppDevices, &uiDeviceCount));
	if (!uiDeviceCount) {
		hr = E_FAIL;
		goto done;
	}

	for (size_t idx = 0; idx < uiDeviceCount; idx++) {

		hr = ppDevices[idx]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
							&wszSymbolicLink, &cch);
		if (FAILED(hr)) {
			goto done;
		}

		CameraInformation info;
		info.SymbolicLink = wszSymbolicLink;
		CoTaskMemFree(wszSymbolicLink);

		hr = ppDevices[idx]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &wszFriendlyName, &cch);
		if (FAILED(hr)) {
			goto done;
		}

		info.FriendlyName = wszFriendlyName;
		CoTaskMemFree(wszFriendlyName);

		cameras.push_back(info);
	}

done:

	for (DWORD i = 0; i < uiDeviceCount; i++) {
		if (ppDevices[i]) {
			ppDevices[i]->Release();
		}
	}
	CoTaskMemFree(ppDevices);

	return hr;
}

HRESULT FindMatchingMediaType(IMFMediaType *pType, IMFMediaTypeHandler *pPhyHandler, bool bFindMJPGH264,
			      bool bMatchAspectRatio, IMFMediaType **ppMatchingType)
{
	if (!pType || !pPhyHandler || !ppMatchingType) {
		return E_INVALIDARG;
	}

	*ppMatchingType = nullptr;

	DWORD cTypes = 0;
	RETURN_IF_FAILED(pPhyHandler->GetMediaTypeCount(&cTypes));

	FrameRate requestedFrameRate = {0};
	FrameSize requestedFrameSize = {0};

	RETURN_IF_FAILED(
		MFGetAttributeSize(pType, MF_MT_FRAME_SIZE, &requestedFrameSize.width, &requestedFrameSize.height));
	RETURN_IF_FAILED(MFGetAttributeRatio(pType, MF_MT_FRAME_RATE, &requestedFrameRate.numerator,
					     &requestedFrameRate.denominator));

	bool found = false;
	FrameRate frameRate = {0};
	FrameSize frameSize = {0};
	FrameSize matchingSize = {0};

	GUID majorType, subType;
	wil::com_ptr_nothrow<IMFMediaType> spMatchingPhyType;

	long _area = requestedFrameSize.width * requestedFrameSize.height;
	long _delta = LONG_MAX;
	wil::com_ptr_nothrow<IMFMediaType> spPhyType;
	for (DWORD i = 0; i < cTypes; i++) {
		RETURN_IF_FAILED(pPhyHandler->GetMediaTypeByIndex(i, &spPhyType));
		RETURN_IF_FAILED(spPhyType->GetGUID(MF_MT_MAJOR_TYPE, &majorType));

		if (majorType != MFMediaType_Video) {
			return E_UNEXPECTED;
		}

		RETURN_IF_FAILED(spPhyType->GetGUID(MF_MT_SUBTYPE, &subType));

		if (bFindMJPGH264 && (subType != MFVideoFormat_MJPG && subType != MFVideoFormat_H264)) {
			spPhyType.reset();
			continue;
		}

		RETURN_IF_FAILED(MFGetAttributeRatio(spPhyType.get(), MF_MT_FRAME_RATE, &frameRate.numerator,
						     &frameRate.denominator));

		if (frameRate.numerator != requestedFrameRate.numerator ||
		    frameRate.denominator != requestedFrameRate.denominator) {
			spPhyType.reset();
			continue;
		}

		RETURN_IF_FAILED(
			MFGetAttributeSize(spPhyType.get(), MF_MT_FRAME_SIZE, &frameSize.width, &frameSize.height));

		double aspect_ratio = (double)frameSize.width / (double)frameSize.height;
		double _aspect_ratio = (double)requestedFrameSize.width / (double)requestedFrameSize.height;
		if (bMatchAspectRatio && fabs(aspect_ratio - _aspect_ratio) > 0.1) {
			spPhyType.reset();
			continue;
		}

		long area = frameSize.width * frameSize.height;
		long delta = abs(_area - area);
		if (delta < _delta) {
			_delta = delta;
			spMatchingPhyType = nullptr;
			spMatchingPhyType = spPhyType;
			matchingSize.width = frameSize.width;
			matchingSize.height = frameSize.height;
		}

		spPhyType.reset();
	}

	if (!spMatchingPhyType) {
		return E_UNEXPECTED;
	}

	printf("%d x %d : %d x %d - %d / %d : %d / %d", matchingSize.width, matchingSize.height,
	       requestedFrameSize.width, requestedFrameSize.height, frameRate.numerator, frameRate.denominator,
	       requestedFrameRate.numerator, requestedFrameRate.denominator);

	wil::com_ptr_nothrow<IMFMediaType> spMatchingPhyTypeClone;
	RETURN_IF_FAILED(MFCreateMediaType(&spMatchingPhyTypeClone));
	RETURN_IF_FAILED(spMatchingPhyType->CopyAllItems(spMatchingPhyTypeClone.get()));
	*ppMatchingType = spMatchingPhyTypeClone.detach();

	return S_OK;
}

HRESULT CheckCompressedMediaType(IMFMediaTypeHandler *pPhyHandler, bool &bHasMjpgType, bool &bHasH264Type)
{
	bHasMjpgType = false;
	bHasH264Type = false;

	DWORD cTypes = 0;
	RETURN_IF_FAILED(pPhyHandler->GetMediaTypeCount(&cTypes));

	wil::com_ptr_nothrow<IMFMediaType> spPhyType;
	GUID majorType, subType;
	for (DWORD i = 0; i < cTypes; i++) {
		RETURN_IF_FAILED(pPhyHandler->GetMediaTypeByIndex(i, &spPhyType));
		RETURN_IF_FAILED(spPhyType->GetGUID(MF_MT_MAJOR_TYPE, &majorType));
		if (majorType != MFMediaType_Video) {
			return E_UNEXPECTED;
		}

		RETURN_IF_FAILED(spPhyType->GetGUID(MF_MT_SUBTYPE, &subType));
		if (subType == MFVideoFormat_MJPG) {
			bHasMjpgType = true;
		} else if (subType == MFVideoFormat_H264) {
			bHasH264Type = true;
		}

		spPhyType.reset();
	}

	return S_OK;
}

namespace {
// Frame Server marks types it decodes itself, like NV12 from MJPG. This attribute is not in the SDK headers.
const GUID MF_MT_FSSourceTypeDecoded = {0xea031a62, 0x8bbb, 0x43c5, {0xb5, 0xc4, 0x57, 0x2d, 0x2d, 0x23, 0x1c, 0x18}};

bool IsFrameServerDecoded(IMFMediaType *pType)
{
	return MFGetAttributeUINT32(pType, MF_MT_FSSourceTypeDecoded, FALSE) != FALSE;
}

MF_VIDEO_FORMAT SubtypeToVideoFormat(const GUID &subType)
{
	if (subType == MFVideoFormat_NV12) {
		return MF_VIDEO_FORMAT_NV12;
	}
	if (subType == MFVideoFormat_YUY2) {
		return MF_VIDEO_FORMAT_YUY2;
	}
	if (subType == MFVideoFormat_I420) {
		return MF_VIDEO_FORMAT_I420;
	}
	if (subType == MFVideoFormat_P010) {
		return MF_VIDEO_FORMAT_P010;
	}
	if (subType == MFVideoFormat_RGB32) {
		return MF_VIDEO_FORMAT_XRGB;
	}
	if (subType == MFVideoFormat_ARGB32) {
		return MF_VIDEO_FORMAT_ARGB;
	}
	if (subType == MFVideoFormat_MJPG) {
		return MF_VIDEO_FORMAT_MJPEG;
	}
	if (subType == MFVideoFormat_H264) {
		return MF_VIDEO_FORMAT_H264;
	}
	return MF_VIDEO_FORMAT_UNKNOWN;
}

MF_VIDEO_FORMAT VideoFormatFromType(IMFMediaType *pType)
{
	GUID subType = GUID_NULL;
	if (FAILED(pType->GetGUID(MF_MT_SUBTYPE, &subType))) {
		return MF_VIDEO_FORMAT_UNKNOWN;
	}

	MF_VIDEO_FORMAT format = SubtypeToVideoFormat(subType);
	if (format != MF_VIDEO_FORMAT_UNKNOWN && IsFrameServerDecoded(pType)) {
		format = static_cast<MF_VIDEO_FORMAT>(format | MF_VIDEO_FORMAT_DECODED);
	}
	return format;
}

// Lower is better. Uncompressed formats first, so OBS gets frames without decoding.
int SubtypeRank(IMFMediaType *pType)
{
	GUID subType = GUID_NULL;
	if (FAILED(pType->GetGUID(MF_MT_SUBTYPE, &subType))) {
		return INT_MAX;
	}

	if (IsFrameServerDecoded(pType)) {
		return 4;
	}
	if (subType == MFVideoFormat_NV12) {
		return 0;
	}
	if (subType == MFVideoFormat_YUY2) {
		return 1;
	}
	if (subType == MFVideoFormat_I420) {
		return 2;
	}
	if (subType == MFVideoFormat_MJPG) {
		return 3;
	}
	if (subType == MFVideoFormat_RGB32 || subType == MFVideoFormat_ARGB32) {
		return 5;
	}
	if (subType == MFVideoFormat_P010) {
		return 6;
	}
	if (subType == MFVideoFormat_H264) {
		return 7;
	}
	return 100;
}
} // namespace

HRESULT PhysicalCamera::FindMatchingNativeMediaType(DWORD dwPhyStrmIndex, UINT32 uiWidth, UINT32 uiHeight,
						    UINT32 uiFpsN, UINT32 uiFpsD, IMFMediaType **ppMatchingType)
{
	LONGLONG llInterval = 10000000ll * uiFpsD / uiFpsN;
	return FindMatchingNativeMediaType(dwPhyStrmIndex, uiWidth, uiHeight, llInterval, MF_VIDEO_FORMAT_ANY,
					   ppMatchingType);
}

HRESULT PhysicalCamera::FindMatchingNativeMediaType(DWORD dwPhyStrmIndex, UINT32 uiWidth, UINT32 uiHeight,
						    LONGLONG llInterval, MF_VIDEO_FORMAT videoFormat,
						    IMFMediaType **ppMatchingType)
{
	printf("%s, Begin\n", __FUNCSIG__);
	HRESULT hr = S_OK;

	GUID majorType;
	wil::com_ptr_nothrow<IMFPresentationDescriptor> spPhyPresDesc = nullptr;
	RETURN_IF_FAILED(m_spDevSource->CreatePresentationDescriptor(&spPhyPresDesc));

	DWORD dwPhyStrmDescCount = 0;
	RETURN_IF_FAILED(spPhyPresDesc->GetStreamDescriptorCount(&dwPhyStrmDescCount));

	*ppMatchingType = nullptr;
	wil::com_ptr_nothrow<IMFStreamDescriptor> spPhyStrmDesc;
	wil::com_ptr_nothrow<IMFMediaTypeHandler> spPhyHandler;

	printf("%s, To get stream descriptor\n", __FUNCSIG__);
	BOOL fSelected;
	RETURN_IF_FAILED(spPhyPresDesc->GetStreamDescriptorByIndex(dwPhyStrmIndex, &fSelected, &spPhyStrmDesc));
	RETURN_IF_FAILED(spPhyStrmDesc->GetMediaTypeHandler(&spPhyHandler));

	DWORD cTypes = 0;
	RETURN_IF_FAILED(spPhyHandler->GetMediaTypeCount(&cTypes));

	wil::com_ptr_nothrow<IMFMediaType> spMatchingPhyType = nullptr;
	wil::com_ptr_nothrow<IMFMediaType> spPhyType = nullptr;

	double maxFramesPerSecond = -1.0;
	int bestRank = INT_MAX;
	FrameRate frameRate = {0};
	FrameSize frameSize = {0};

	for (DWORD i = 0; i < cTypes; i++) {
		RETURN_IF_FAILED(spPhyHandler->GetMediaTypeByIndex(i, &spPhyType));
		RETURN_IF_FAILED(spPhyType->GetGUID(MF_MT_MAJOR_TYPE, &majorType));

		if (majorType != MFMediaType_Video) {
			return E_UNEXPECTED;
		}

		RETURN_IF_FAILED(MFGetAttributeRatio(spPhyType.get(), MF_MT_FRAME_RATE, &frameRate.numerator,
						     &frameRate.denominator));
		RETURN_IF_FAILED(
			MFGetAttributeSize(spPhyType.get(), MF_MT_FRAME_SIZE, &frameSize.width, &frameSize.height));

		bool formatMatches = videoFormat == MF_VIDEO_FORMAT_ANY ||
				     VideoFormatFromType(spPhyType.get()) == videoFormat;

		if (formatMatches && frameSize.width == uiWidth && frameSize.height == uiHeight) {
			double frameRateValue =
				static_cast<double>(frameRate.numerator) / static_cast<double>(frameRate.denominator);
			int rank = SubtypeRank(spPhyType.get());

			bool better = false;
			if (llInterval == 0) {
				better = frameRateValue > maxFramesPerSecond + 0.01 ||
					 (fabs(frameRateValue - maxFramesPerSecond) <= 0.01 && rank < bestRank);
			} else {
				double fps = kTimeUnitsPerSecond / (double)llInterval;
				better = fabs(fps - frameRateValue) < 0.1 && rank < bestRank;
			}

			if (better) {
				spMatchingPhyType = spPhyType;
				maxFramesPerSecond = frameRateValue;
				bestRank = rank;
			}
		}

		spPhyType.reset();
	}

	if (!spMatchingPhyType) {
		return E_UNEXPECTED;
	}

	wil::com_ptr_nothrow<IMFMediaType> spMatchingPhyTypeClone;
	RETURN_IF_FAILED(MFCreateMediaType(&spMatchingPhyTypeClone));
	RETURN_IF_FAILED(spMatchingPhyType->CopyAllItems(spMatchingPhyTypeClone.get()));
	*ppMatchingType = spMatchingPhyTypeClone.detach();

	printf("%s, End\n", __FUNCSIG__);
	return hr;
}

HRESULT
PhysicalCamera::GetStreamCapabilities(DWORD dwPhyStrmIndex, std::vector<StreamInformation> &strmCaps)
{
	if (!m_spDevSource) {
		return E_POINTER;
	}

	wil::com_ptr_nothrow<IMFPresentationDescriptor> spPhyPresDesc = nullptr;
	RETURN_IF_FAILED(m_spDevSource->CreatePresentationDescriptor(&spPhyPresDesc));

	DWORD dwPhyStrmDescCount = 0;
	RETURN_IF_FAILED(spPhyPresDesc->GetStreamDescriptorCount(&dwPhyStrmDescCount));

	wil::com_ptr_nothrow<IMFStreamDescriptor> spPhyStrmDesc;
	wil::com_ptr_nothrow<IMFMediaTypeHandler> spPhyHandler;

	BOOL fSelected;
	RETURN_IF_FAILED(spPhyPresDesc->GetStreamDescriptorByIndex(dwPhyStrmIndex, &fSelected, &spPhyStrmDesc));
	RETURN_IF_FAILED(spPhyStrmDesc->GetMediaTypeHandler(&spPhyHandler));

	DWORD cTypes = 0;
	RETURN_IF_FAILED(spPhyHandler->GetMediaTypeCount(&cTypes));

	wil::com_ptr_nothrow<IMFMediaType> spPhyType;
	GUID majorType, subType;
	for (DWORD i = 0; i < cTypes; i++) {
		RETURN_IF_FAILED(spPhyHandler->GetMediaTypeByIndex(i, &spPhyType));
		RETURN_IF_FAILED(spPhyType->GetGUID(MF_MT_MAJOR_TYPE, &majorType));
		if (majorType != MFMediaType_Video) {
			return E_UNEXPECTED;
		}

		RETURN_IF_FAILED(spPhyType->GetGUID(MF_MT_SUBTYPE, &subType));

		FrameRate frameRate = {0};
		FrameSize frameSize = {0};

		RETURN_IF_FAILED(
			MFGetAttributeSize(spPhyType.get(), MF_MT_FRAME_SIZE, &frameSize.width, &frameSize.height));
		RETURN_IF_FAILED(MFGetAttributeRatio(spPhyType.get(), MF_MT_FRAME_RATE, &frameRate.numerator,
						     &frameRate.denominator));

		StreamInformation cap;
		cap.guidSubtype = subType;
		cap.format = VideoFormatFromType(spPhyType.get());
		cap.uiWidth = frameSize.width;
		cap.uiHeight = frameSize.height;
		cap.uiFpsN = frameRate.numerator;
		cap.uiFpsD = frameRate.denominator;
		strmCaps.push_back(cap);

		spPhyType.reset();
	}

	return S_OK;
}

HRESULT CreateMediaTypeFrom(IMFMediaType *pType, MF_COLOR_FORMAT fmt, IMFMediaType **ppType)
{
	wil::com_ptr_nothrow<IMFMediaType> spTypeClone;
	RETURN_IF_FAILED(MFCreateMediaType(&spTypeClone));
	RETURN_IF_FAILED(pType->CopyAllItems(spTypeClone.get()));

	UINT32 uiWidth, uiHeight;
	RETURN_IF_FAILED(MFGetAttributeSize(spTypeClone.get(), MF_MT_FRAME_SIZE, &uiWidth, &uiHeight));

	UINT32 uiFpsN, uiFpsD;
	RETURN_IF_FAILED(MFGetAttributeRatio(spTypeClone.get(), MF_MT_FRAME_RATE, &uiFpsN, &uiFpsD));

	GUID mffmt = GUID_NULL;
	double bitsPerPixel = 0.0;

	switch (fmt) {
	case MF_COLOR_FORMAT_NV12:
		mffmt = MFVideoFormat_NV12;
		bitsPerPixel = 12.0;
		break;
	case MF_COLOR_FORMAT_I420:
		mffmt = MFVideoFormat_I420;
		bitsPerPixel = 12.0;
		break;
	case MF_COLOR_FORMAT_YUY2:
		mffmt = MFVideoFormat_YUY2;
		bitsPerPixel = 16.0;
		break;
	case MF_COLOR_FORMAT_P010:
		mffmt = MFVideoFormat_P010;
		bitsPerPixel = 24.0;
		break;
	case MF_COLOR_FORMAT_ARGB:
		mffmt = MFVideoFormat_ARGB32;
		bitsPerPixel = 32.0;
		break;
	case MF_COLOR_FORMAT_XRGB:
		mffmt = MFVideoFormat_RGB32;
		bitsPerPixel = 32.0;
		break;
	default:
		return E_INVALIDARG;
	}

	uint32_t bitrate = (uint32_t)(uiWidth * uiHeight * bitsPerPixel * uiFpsN / uiFpsD);

	RETURN_IF_FAILED(spTypeClone->SetGUID(MF_MT_SUBTYPE, mffmt));
	RETURN_IF_FAILED(spTypeClone->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
	RETURN_IF_FAILED(spTypeClone->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
	RETURN_IF_FAILED(MFSetAttributeRatio(spTypeClone.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));

	RETURN_IF_FAILED(spTypeClone->SetUINT32(MF_MT_AVG_BITRATE, bitrate));

	*ppType = spTypeClone.detach();

	return S_OK;
}

namespace {
// Formats OBS takes directly. Everything else, like MJPG and H264, is decoded to NV12 by the source reader.
MF_COLOR_FORMAT NativeColorFormat(const GUID &subType)
{
	if (subType == MFVideoFormat_YUY2) {
		return MF_COLOR_FORMAT_YUY2;
	}
	if (subType == MFVideoFormat_I420) {
		return MF_COLOR_FORMAT_I420;
	}
	if (subType == MFVideoFormat_P010) {
		return MF_COLOR_FORMAT_P010;
	}
	if (subType == MFVideoFormat_RGB32) {
		return MF_COLOR_FORMAT_XRGB;
	}
	if (subType == MFVideoFormat_ARGB32) {
		return MF_COLOR_FORMAT_ARGB;
	}
	return MF_COLOR_FORMAT_NV12;
}

bool IsFullRange(IMFMediaType *pNativeType, const GUID &nativeSubtype, MF_COLOR_FORMAT outputFormat)
{
	if (outputFormat == MF_COLOR_FORMAT_ARGB || outputFormat == MF_COLOR_FORMAT_XRGB) {
		return true;
	}

	UINT32 range = MFGetAttributeUINT32(pNativeType, MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_Unknown);
	if (range == MFNominalRange_0_255) {
		return true;
	}
	if (range == MFNominalRange_16_235) {
		return false;
	}

	// JPEG is full range. Frame Server decodes from MJPG in practice, so treat its output the same way.
	return nativeSubtype == MFVideoFormat_MJPG || IsFrameServerDecoded(pNativeType);
}
} // namespace

HRESULT GetDefaultStride(IMFMediaType *pType, LONG *plStride)
{
	LONG lStride = 0;
	HRESULT hr = pType->GetUINT32(MF_MT_DEFAULT_STRIDE, reinterpret_cast<UINT32 *>(&lStride));
	if (FAILED(hr)) {
		FrameSize frameSize = {0};
		GUID subType = GUID_NULL;

		RETURN_IF_FAILED(pType->GetGUID(MF_MT_SUBTYPE, &subType));
		RETURN_IF_FAILED(MFGetAttributeSize(pType, MF_MT_FRAME_SIZE, &frameSize.width, &frameSize.height));
		RETURN_IF_FAILED(MFGetStrideForBitmapInfoHeader(subType.Data1, frameSize.width, &lStride));
	}
	*plStride = lStride;
	return S_OK;
}

HRESULT PhysicalCamera::SetOutputResolution(DWORD dwPhyStrmIndex, UINT32 uiWidth, UINT32 uiHeight, LONGLONG llInterval,
					    MF_VIDEO_FORMAT videoFormat, MF_COLOR_FORMAT fmt)
{
	printf("%s, Begin\n", __FUNCSIG__);
	winrt::slim_lock_guard lock(m_Lock);

	if (!m_spSourceReader) {
		return E_POINTER;
	}

	wil::com_ptr_nothrow<IMFMediaType> spMatchingType = nullptr;

	RETURN_IF_FAILED(FindMatchingNativeMediaType(dwPhyStrmIndex, uiWidth, uiHeight, llInterval, videoFormat,
						     &spMatchingType));

	GUID nativeSubtype = GUID_NULL;
	RETURN_IF_FAILED(spMatchingType->GetGUID(MF_MT_SUBTYPE, &nativeSubtype));

	if (fmt == MF_COLOR_FORMAT_NATIVE) {
		// The segmentation mask is written into the alpha channel, so those cameras keep ARGB.
		if (SupportsBackgroundSegmentation()) {
			fmt = MF_COLOR_FORMAT_ARGB;
		} else {
			fmt = NativeColorFormat(nativeSubtype);
		}
	}

	m_fullRange = IsFullRange(spMatchingType.get(), nativeSubtype, fmt);

	wil::com_ptr_nothrow<IMFMediaType> spOutputType = nullptr;
	RETURN_IF_FAILED(CreateMediaTypeFrom(spMatchingType.get(), fmt, &spOutputType));

	DWORD dwStreamFlags;
	wil::com_ptr_nothrow<IMFSourceReaderEx> spSourceReaderEx;
	RETURN_IF_FAILED(m_spSourceReader->QueryInterface(&spSourceReaderEx));
	RETURN_IF_FAILED(spSourceReaderEx->SetNativeMediaType(dwPhyStrmIndex, spMatchingType.get(), &dwStreamFlags));
	RETURN_IF_FAILED(m_spSourceReader->SetCurrentMediaType(dwPhyStrmIndex, NULL, spOutputType.get()));
	RETURN_IF_FAILED(m_spSourceReader->SetStreamSelection(dwPhyStrmIndex, TRUE));
	RETURN_IF_FAILED(GetDefaultStride(spOutputType.get(), &m_lDefaultStride));

	m_uiWidth = uiWidth;
	m_uiHeight = uiHeight;
	m_fmt = fmt;
	m_videoFormat = VideoFormatFromType(spMatchingType.get());

	printf("%s, End\n", __FUNCSIG__);
	return S_OK;
}

HRESULT PhysicalCamera::GetCurrentStreamInformation(DWORD dwPhyStrmIndex, StreamInformation &strmInfo)
{
	printf("%s, Begin\n", __FUNCSIG__);

	strmInfo = {0};

	winrt::slim_lock_guard lock(m_Lock);
	if (!m_spSourceReader) {
		return E_POINTER;
	}

	wil::com_ptr_nothrow<IMFMediaType> spType;
	RETURN_IF_FAILED(m_spSourceReader->GetCurrentMediaType(dwPhyStrmIndex, &spType));

	GUID majorType, subType;
	RETURN_IF_FAILED(spType->GetGUID(MF_MT_MAJOR_TYPE, &majorType));
	if (majorType != MFMediaType_Video) {
		printf("%s, Not Video Type\n", __FUNCSIG__);
		return E_UNEXPECTED;
	}

	RETURN_IF_FAILED(spType->GetGUID(MF_MT_SUBTYPE, &subType));

	FrameRate frameRate = {0};
	FrameSize frameSize = {0};

	RETURN_IF_FAILED(MFGetAttributeSize(spType.get(), MF_MT_FRAME_SIZE, &frameSize.width, &frameSize.height));
	RETURN_IF_FAILED(
		MFGetAttributeRatio(spType.get(), MF_MT_FRAME_RATE, &frameRate.numerator, &frameRate.denominator));

	strmInfo.guidSubtype = subType;
	strmInfo.uiWidth = frameSize.width;
	strmInfo.uiHeight = frameSize.height;
	strmInfo.uiFpsN = frameRate.numerator;
	strmInfo.uiFpsD = frameRate.denominator;

	printf("%s, End\n", __FUNCSIG__);
	return S_OK;
}

bool PhysicalCamera::SupportsBackgroundSegmentation()
{
	if (!m_spExtController) {
		return false;
	}

	wil::com_ptr_nothrow<IMFExtendedCameraControl> spExtControl;
	return SUCCEEDED(m_spExtController->GetExtendedCameraControl(
		KSCAMERA_EXTENDEDPROP_FILTERSCOPE, KSPROPERTY_CAMERACONTROL_EXTENDED_BACKGROUNDSEGMENTATION,
		&spExtControl));
}

HRESULT PhysicalCamera::SetBlur(bool blur, bool shallowFocus, bool mask)
{
	printf("%s, %d, Begin\n", __FUNCSIG__, __LINE__);
	winrt::slim_lock_guard lock(m_Lock);

	ULONG ulPropertyId = KSPROPERTY_CAMERACONTROL_EXTENDED_BACKGROUNDSEGMENTATION;
	wil::com_ptr<IMFExtendedCameraControl> spExtControl = nullptr;

	ULONGLONG ulFlags = KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_OFF;

	HRESULT hr = m_spExtController->GetExtendedCameraControl(KSCAMERA_EXTENDEDPROP_FILTERSCOPE, ulPropertyId,
								 &spExtControl);
	if (FAILED(hr)) {
		printf("Failed to GetExtendedCameraControl, hr = 0x%x\n", hr);
		goto done;
	}

	if (blur) {
		ulFlags = KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_BLUR;
		if (shallowFocus) {
			ulFlags |= KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_SHALLOWFOCUS;
		}
	}

	if (mask) {
		ulFlags |= KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_MASK;
	}

	hr = spExtControl->SetFlags(ulFlags);
	if (FAILED(hr)) {
		printf("Failed to SetFlags, hr = 0x%x\n", hr);
		goto done;
	}

	hr = spExtControl->CommitSettings();
	if (FAILED(hr)) {
		printf("Failed to CommitSettings, hr = 0x%x\n", hr);
		goto done;
	}

	for (auto &setting : s_MepSettings) {
		if (setting.SymbolicLink == m_wsSymbolicName) {
			setting.Blur = blur;
			setting.ShallowFocus = shallowFocus;
			setting.Mask = mask;
			break;
		}
	}

done:

	printf("%s, %d, End, hr = 0x%x\n", __FUNCSIG__, __LINE__, hr);
	return hr;
}

HRESULT PhysicalCamera::GetBlur(bool &blur, bool &shallowFocus, bool &mask)
{
	printf("%s, %d, Begin\n", __FUNCSIG__, __LINE__);
	winrt::slim_lock_guard lock(m_Lock);

	ULONG ulPropertyId = KSPROPERTY_CAMERACONTROL_EXTENDED_BACKGROUNDSEGMENTATION;
	wil::com_ptr<IMFExtendedCameraControl> spExtControl = nullptr;

	ULONGLONG ulFlags = KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_OFF;

	HRESULT hr = m_spExtController->GetExtendedCameraControl(KSCAMERA_EXTENDEDPROP_FILTERSCOPE, ulPropertyId,
								 &spExtControl);
	if (FAILED(hr)) {
		printf("Failed to GetExtendedCameraControl, hr = 0x%x\n", hr);
		return hr;
	}

	ulFlags = spExtControl->GetFlags();

	blur = ulFlags & KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_BLUR;
	shallowFocus = ulFlags & KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_SHALLOWFOCUS;
	mask = ulFlags & KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_MASK;

	printf("%s, %d, End, hr = 0x%x\n", __FUNCSIG__, __LINE__, hr);
	return hr;
}

HRESULT PhysicalCamera::SetAutoFraming(bool enable)
{
	printf("%s, %d, Begin\n", __FUNCSIG__, __LINE__);
	winrt::slim_lock_guard lock(m_Lock);

	ULONG ulPropertyId = KSPROPERTY_CAMERACONTROL_EXTENDED_DIGITALWINDOW;
	wil::com_ptr<IMFExtendedCameraControl> spExtControl = nullptr;

	ULONGLONG ulFlags = KSCAMERA_EXTENDEDPROP_DIGITALWINDOW_MANUAL;

	HRESULT hr = m_spExtController->GetExtendedCameraControl(KSCAMERA_EXTENDEDPROP_FILTERSCOPE, ulPropertyId,
								 &spExtControl);
	if (FAILED(hr)) {
		printf("Failed to GetExtendedCameraControl, hr = 0x%x\n", hr);
		goto done;
	}

	printf("%s, Succeeded to GetExtendedCameraControl\n", __FUNCSIG__);

	if (enable) {
		ulFlags = KSCAMERA_EXTENDEDPROP_DIGITALWINDOW_AUTOFACEFRAMING;
	}

	hr = spExtControl->SetFlags(ulFlags);
	if (FAILED(hr)) {
		printf("Failed to SetFlags, hr = 0x%x\n", hr);
		goto done;
	}

	printf("%s, Succeeded to SetFlags\n", __FUNCSIG__);

	hr = spExtControl->CommitSettings();
	if (FAILED(hr)) {
		printf("Failed to CommitSettings, hr = 0x%x\n", hr);
		goto done;
	}

	for (auto &setting : s_MepSettings) {
		if (setting.SymbolicLink == m_wsSymbolicName) {
			setting.AutoFraming = enable;
			break;
		}
	}

	printf("%s, Succeeded to CommitSettings\n", __FUNCSIG__);

done:

	printf("%s, %d, End, hr = 0x%x\n", __FUNCSIG__, __LINE__, hr);
	return hr;
}

HRESULT PhysicalCamera::GetAutoFraming(bool &enable)
{
	printf("%s, %d, Begin\n", __FUNCSIG__, __LINE__);
	winrt::slim_lock_guard lock(m_Lock);

	ULONG ulPropertyId = KSPROPERTY_CAMERACONTROL_EXTENDED_DIGITALWINDOW;
	wil::com_ptr<IMFExtendedCameraControl> spExtControl = nullptr;

	ULONGLONG ulFlags = KSCAMERA_EXTENDEDPROP_DIGITALWINDOW_MANUAL;

	HRESULT hr = m_spExtController->GetExtendedCameraControl(KSCAMERA_EXTENDEDPROP_FILTERSCOPE, ulPropertyId,
								 &spExtControl);
	if (FAILED(hr)) {
		printf("Failed to GetExtendedCameraControl, hr = 0x%x\n", hr);
		return hr;
	}

	enable = false;
	ulFlags = spExtControl->GetFlags();
	if (ulFlags & KSCAMERA_EXTENDEDPROP_DIGITALWINDOW_AUTOFACEFRAMING) {
		enable = true;
	}

	printf("%s, %d, End, hr = 0x%x\n", __FUNCSIG__, __LINE__, hr);
	return hr;
}

HRESULT PhysicalCamera::SetEyeGazeCorrection(bool enable)
{
	printf("%s, %d, Begin\n", __FUNCSIG__, __LINE__);
	winrt::slim_lock_guard lock(m_Lock);

	ULONG ulPropertyId = KSPROPERTY_CAMERACONTROL_EXTENDED_EYEGAZECORRECTION;
	wil::com_ptr<IMFExtendedCameraControl> spExtControl = nullptr;

	ULONGLONG ulFlags = KSCAMERA_EXTENDEDPROP_EYEGAZECORRECTION_OFF;

	HRESULT hr = m_spExtController->GetExtendedCameraControl(KSCAMERA_EXTENDEDPROP_FILTERSCOPE, ulPropertyId,
								 &spExtControl);
	if (FAILED(hr)) {
		printf("Failed to GetExtendedCameraControl, hr = 0x%x\n", hr);
		goto done;
	}

	if (enable) {
		ulFlags = KSCAMERA_EXTENDEDPROP_EYEGAZECORRECTION_ON;
	}

	hr = spExtControl->SetFlags(ulFlags);
	if (FAILED(hr)) {
		printf("Failed to SetFlags, hr = 0x%x\n", hr);
		goto done;
	}

	hr = spExtControl->CommitSettings();
	if (FAILED(hr)) {
		printf("Failed to CommitSettings, hr = 0x%x\n", hr);
		goto done;
	}

	for (auto &setting : s_MepSettings) {
		if (setting.SymbolicLink == m_wsSymbolicName) {
			setting.EyeGazeCorrection = enable;
			break;
		}
	}

done:

	printf("%s, %d, End, hr = 0x%x\n", __FUNCSIG__, __LINE__, hr);
	return hr;
}

HRESULT PhysicalCamera::GetEyeGazeCorrection(bool &enable)
{
	printf("%s, %d, Begin\n", __FUNCSIG__, __LINE__);
	winrt::slim_lock_guard lock(m_Lock);

	ULONG ulPropertyId = KSPROPERTY_CAMERACONTROL_EXTENDED_EYEGAZECORRECTION;
	wil::com_ptr<IMFExtendedCameraControl> spExtControl = nullptr;

	ULONGLONG ulFlags = KSCAMERA_EXTENDEDPROP_EYEGAZECORRECTION_OFF;

	HRESULT hr = m_spExtController->GetExtendedCameraControl(KSCAMERA_EXTENDEDPROP_FILTERSCOPE, ulPropertyId,
								 &spExtControl);
	if (FAILED(hr)) {
		printf("Failed to GetExtendedCameraControl, hr = 0x%x\n", hr);
		return hr;
	}

	enable = false;
	ulFlags = spExtControl->GetFlags();
	if (ulFlags & KSCAMERA_EXTENDEDPROP_EYEGAZECORRECTION_ON) {
		enable = true;
	}

	printf("%s, %d, End, hr = 0x%x\n", __FUNCSIG__, __LINE__, hr);
	return hr;
}

std::vector<MepSetting> PhysicalCamera::s_MepSettings;
HRESULT PhysicalCamera::GetMepSetting(MepSetting &setting)
{
	bool blur, shallowfocus, mask, autoframing, eyegaze;

	if (m_spExtController == nullptr) {
		return S_OK;
	}

	RETURN_IF_FAILED(GetBlur(blur, shallowfocus, mask));
	setting.Blur = blur;
	setting.ShallowFocus = shallowfocus;
	setting.Mask = mask;

	RETURN_IF_FAILED(GetAutoFraming(autoframing));
	setting.AutoFraming = autoframing;

	RETURN_IF_FAILED(GetEyeGazeCorrection(eyegaze));
	setting.EyeGazeCorrection = eyegaze;

	return S_OK;
}

HRESULT PhysicalCamera::SetMepSetting(MepSetting &setting)
{
	RETURN_IF_FAILED(SetBlur(setting.Blur, setting.ShallowFocus, setting.Mask));
	RETURN_IF_FAILED(SetAutoFraming(setting.AutoFraming));
	RETURN_IF_FAILED(SetEyeGazeCorrection(setting.EyeGazeCorrection));
	return S_OK;
}

HRESULT PhysicalCamera::SaveSettingsToDefault()
{
	bool found = false;
	for (auto &setting : s_MepSettings) {
		if (setting.SymbolicLink == m_wsSymbolicName) {
			RETURN_IF_FAILED(GetMepSetting(setting));
			found = true;
			break;
		}
	}

	if (!found) {
		MepSetting setting;
		setting.SymbolicLink = m_wsSymbolicName;
		RETURN_IF_FAILED(GetMepSetting(setting));
		s_MepSettings.push_back(setting);
	}
	return S_OK;
}

HRESULT PhysicalCamera::RestoreDefaultSettings()
{
	for (auto &setting : s_MepSettings) {
		if (setting.SymbolicLink == m_wsSymbolicName) {
			RETURN_IF_FAILED(SetMepSetting(setting));
			break;
		}
	}

	return S_OK;
}
