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

#include "DeviceEnumerator.h"
#include "MediaFoundationSourceInput.hpp"

#include <cinttypes>

DWORD CALLBACK MediaFoundationSourceThread(LPVOID ptr)
{
	MediaFoundationSourceInput *input = (MediaFoundationSourceInput *)ptr;
	os_set_thread_name("win-mediafoundation: MediaFoundationSourceThread");
	if (SUCCEEDED(CoInitialize(nullptr))) {
		if (SUCCEEDED(MFStartup(MF_VERSION))) {
			input->MediaFoundationSourceLoop();
			MFShutdown();
		}
		CoUninitialize();
	}
	return 0;
}

MediaFoundationSourceInput::MediaFoundationSourceInput(obs_source_t *source_, obs_data_t *settings) : source(source_)
{
	memset(&frame, 0, sizeof(frame));

	semaphore = CreateSemaphore(nullptr, 0, 0x7FFFFFFF, nullptr);
	if (!semaphore) {
		throw "Failed to create semaphore";
	}

	activated_event = CreateEvent(nullptr, false, false, nullptr);
	if (!activated_event) {
		throw "Failed to create activated_event";
	}

	saved_event = CreateEvent(nullptr, false, false, nullptr);
	if (!saved_event) {
		throw "Failed to create saved_event";
	}

	thread = CreateThread(nullptr, 0, MediaFoundationSourceThread, this, 0, nullptr);
	if (!thread) {
		throw "Failed to create thread";
	}

	deactivateWhenNotShowing = obs_data_get_bool(settings, MFCapture::kDeactivateWns.data());

	if (obs_data_get_bool(settings, "active")) {
		bool showing = obs_source_showing(source);
		if (!deactivateWhenNotShowing || showing) {
			QueueActivate(settings);
		}

		active = true;
	}
}

void MediaFoundationSourceInput::MediaFoundationSourceLoop()
{
	while (true) {
		DWORD ret = MsgWaitForMultipleObjects(1, &semaphore, false, INFINITE, QS_ALLINPUT);
		if (ret == (WAIT_OBJECT_0 + 1)) {
			ProcessMessages();
			continue;
		} else if (ret != WAIT_OBJECT_0) {
			break;
		}

		MFCapture::Action action = MFCapture::Action::None;
		{
			CriticalScope scope(mutex);
			if (actions.size()) {
				action = actions.front();
				actions.erase(actions.begin());
			}
		}

		switch (action) {
		case MFCapture::Action::Activate:
		case MFCapture::Action::ActivateBlock: {
			bool block = action == MFCapture::Action::ActivateBlock;

			obs_data_t *settings;
			settings = obs_source_get_settings(source);
			if (!Activate(settings)) {
				obs_source_output_video2(source, nullptr);
			}
			if (block) {
				SetEvent(activated_event);
			}
			obs_data_release(settings);
			break;
		}

		case MFCapture::Action::Deactivate:
			Deactivate();
			break;

		case MFCapture::Action::Shutdown:
			if (mfcaptureDevice) {
				MF_Stop(mfcaptureDevice);
				MF_Destroy(mfcaptureDevice);
				mfcaptureDevice = nullptr;
			}
			return;

		case MFCapture::Action::SaveSettings:
			SaveVideoProperties();
			break;

		case MFCapture::Action::RestoreSettings:
			if (mfcaptureDevice) {
				MF_RestoreDefaultSettings(mfcaptureDevice);
			}
			break;
		case MFCapture::Action::None:;
		}
	}
}

void MediaFoundationSourceInput::OnReactivate()
{
	SetActive(true);
}

namespace {
enum video_format ConvertColorFormat(MF_COLOR_FORMAT format)
{
	switch (format) {
	case MF_COLOR_FORMAT_NV12:
		return VIDEO_FORMAT_NV12;
	case MF_COLOR_FORMAT_I420:
		return VIDEO_FORMAT_I420;
	case MF_COLOR_FORMAT_YUY2:
		return VIDEO_FORMAT_YUY2;
	case MF_COLOR_FORMAT_P010:
		return VIDEO_FORMAT_P010;
	case MF_COLOR_FORMAT_ARGB:
		return VIDEO_FORMAT_BGRA;
	case MF_COLOR_FORMAT_XRGB:
		return VIDEO_FORMAT_BGRX;
	default:
		return VIDEO_FORMAT_NONE;
	}
}

enum video_trc GetTransferFunction(enum video_colorspace cs)
{
	switch (cs) {
	case VIDEO_CS_2100_PQ:
		return VIDEO_TRC_PQ;
	case VIDEO_CS_2100_HLG:
		return VIDEO_TRC_HLG;
	default:
		return VIDEO_TRC_SRGB;
	}
}
} // namespace

void MediaFoundationSourceInput::OnVideoData(const MF_VideoFrame *mfFrame, long long llTimestamp)
{
	if (firstframe) {
		QueueAction(MFCapture::Action::RestoreSettings);
		firstframe = false;
		return;
	}

	enum video_format format = ConvertColorFormat(mfFrame->format);
	if (format == VIDEO_FORMAT_NONE) {
		return;
	}

	enum video_range_type range = rangeSetting;
	if (range == VIDEO_RANGE_DEFAULT) {
		range = mfFrame->fullRange ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL;
	}

	if (format != frame.format || range != frame.range) {
		frame.format = format;
		frame.range = range;

		// Same default as DirectShow: 10-bit capture is treated as HDR.
		enum video_colorspace cs = colorSpace;
		if (cs == VIDEO_CS_DEFAULT && format == VIDEO_FORMAT_P010) {
			cs = VIDEO_CS_2100_PQ;
		}
		frame.trc = GetTransferFunction(cs);

		if (!video_format_get_parameters_for_format(cs, range, format, frame.color_matrix,
							    frame.color_range_min, frame.color_range_max)) {
			blog(LOG_ERROR, "Failed to get video format parameters for video format %u", format);
		}

		blog(LOG_INFO, "[MediaFoundation Device: '%s'] frames: %s, %s range, %s", obs_source_get_name(source),
		     get_video_format_name(format), get_video_range_name(format, range), get_video_colorspace_name(cs));
	}

	frame.timestamp = static_cast<uint64_t>(llTimestamp * 100);
	frame.width = mfFrame->width;
	frame.height = mfFrame->height;
	frame.flip = flip != mfFrame->flip;
	frame.flags = format == VIDEO_FORMAT_BGRA ? OBS_SOURCE_FRAME_LINEAR_ALPHA : 0;

	for (size_t i = 0; i < 4; i++) {
		frame.data[i] = mfFrame->data[i];
		frame.linesize[i] = mfFrame->linesize[i];
	}

	obs_source_output_video2(source, &frame);
}

void MediaFoundationSourceInput::SetupBuffering(obs_data_t *settings)
{
	MFCapture::BufferingType bufType;
	bool useBuffering;

	bufType = static_cast<MFCapture::BufferingType>(obs_data_get_int(settings, MFCapture::kBufferingVal.data()));

	if (bufType == MFCapture::BufferingType::Auto) {
		useBuffering = false;
	} else {
		useBuffering = bufType == MFCapture::BufferingType::On;
	}

	obs_source_set_async_unbuffered(source, !useBuffering);
	obs_source_set_async_decoupled(source, IsDecoupled(videoConfig));
}

void MediaFoundationSourceInput::OnVideoDataStatic(const MF_VideoFrame *mfFrame, long long llTimestamp, void *pUserData)
{
	MediaFoundationSourceInput *pThis = static_cast<MediaFoundationSourceInput *>(pUserData);

	if (pThis) {
		pThis->OnVideoData(mfFrame, llTimestamp);
	}
}

bool MediaFoundationSourceInput::UpdateVideoConfig(obs_data_t *settings)
{
	std::string video_device_id = obs_data_get_string(settings, MFCapture::kVideoDeviceId.data());
	deactivateWhenNotShowing = obs_data_get_bool(settings, MFCapture::kDeactivateWns.data());
	flip = obs_data_get_bool(settings, MFCapture::kFlipImage.data());

	MediaFoundationDeviceId id;
	if (!DecodeDeviceId(id, video_device_id.c_str())) {
		blog(LOG_WARNING, "%s: DecodeDeviceId failed", obs_source_get_name(source));
		return false;
	}

	PropertiesData data;
	DeviceEnumerator mfenum;
	mfenum.Enumerate(data.devices);

	MediaFoundationVideoDevice dev;
	if (!data.GetDevice(dev, video_device_id.c_str())) {
		blog(LOG_WARNING, "%s: data.GetDevice failed", obs_source_get_name(source));
		return false;
	}

	int resType = static_cast<int>(obs_data_get_int(settings, MFCapture::kResType.data()));
	MFCapture::FrameSize size = {0};
	long long interval = 0;
	MF_VIDEO_FORMAT format = MF_VIDEO_FORMAT_ANY;

	if (resType == MFCapture::ResTypeCustom) {
		std::string resolution = obs_data_get_string(settings, MFCapture::kResolution.data());
		if (!ResolutionValid(resolution, size)) {
			blog(LOG_WARNING, "%s: ResolutionValid failed", obs_source_get_name(source));
			return false;
		}

		interval = obs_data_get_int(settings, MFCapture::kFrameInterval.data());
		if (interval == MFCapture::kFpsMatching) {
			interval = GetOBSFPS();
		}

		format = static_cast<MF_VIDEO_FORMAT>(obs_data_get_int(settings, MFCapture::kVideoFormat.data()));

		long long best_interval = std::numeric_limits<long long>::max();
		for (const MediaFoundationVideoInfo &cap : dev.caps) {
			if (ResolutionAvailable(cap, size) && VideoFormatAvailable(cap, format)) {
				SelectClosestFrameRate(interval, best_interval, cap);
			}
		}

		if (best_interval == std::numeric_limits<long long>::max()) {
			blog(LOG_WARNING, "%s: Video format match failed", obs_source_get_name(source));
			return false;
		}

		interval = best_interval;
	}

	videoConfig.name = id.name;
	videoConfig.path = id.path;
	videoConfig.cx = size.width;
	videoConfig.cyAbs = abs(size.height);
	videoConfig.cyFlip = size.height < 0;
	videoConfig.frameInterval = interval;

	mfcaptureDevice = MF_Create(dev.path.c_str());
	if (mfcaptureDevice) {
		HRESULT hr = MF_Prepare(mfcaptureDevice);
		UINT32 w, h, fpsd, fpsn;
		if (SUCCEEDED(hr)) {
			if (resType != MFCapture::ResTypeCustom) {
				hr = MF_GetOutputResolution(mfcaptureDevice, &w, &h, &fpsn, &fpsd);
				if (SUCCEEDED(hr)) {
					interval = 10000000ll * fpsd / fpsn;
				}
			} else {
				w = videoConfig.cx;
				h = videoConfig.cyAbs;
				interval = videoConfig.frameInterval;
			}
		}
		if (SUCCEEDED(hr)) {
			hr = MF_SetOutputResolution(mfcaptureDevice, w, h, interval, format, MF_COLOR_FORMAT_NATIVE);
			videoConfig.cx = w;
			videoConfig.cyAbs = h;
			videoConfig.frameInterval = interval;
		} else {
			blog(LOG_ERROR, "%s: Frame width or height are zero (%" PRIu32 "x%" PRIu32 ")",
			     obs_source_get_name(source), videoConfig.cx, videoConfig.cyAbs);
			return false;
		}
		if (SUCCEEDED(hr)) {
			// With "Any", log the format that was picked.
			MF_GetVideoFormat(mfcaptureDevice, &format);
			firstframe = true;
			hr = MF_Start(mfcaptureDevice, OnVideoDataStatic, this);
		} else {
			blog(LOG_WARNING, "%s: device.SetVideoConfig failed", obs_source_get_name(source));
			return false;
		}
	}

	double fps = 0.0;

	if (videoConfig.frameInterval) {
		fps = 10000000.0 / double(videoConfig.frameInterval);
	}

	BPtr<char> name_utf8;
	BPtr<char> path_utf8;
	os_wcs_to_utf8_ptr(videoConfig.name.c_str(), videoConfig.name.size(), &name_utf8);
	os_wcs_to_utf8_ptr(videoConfig.path.c_str(), videoConfig.path.size(), &path_utf8);

	SetupBuffering(settings);

	DStr formatName = GetVideoFormatName(format);

	blog(LOG_INFO, "---------------------------------");
	blog(LOG_INFO,
	     "[MediaFoundation Device: '%s'] settings updated:\n"
	     "\tvideo device: %s\n"
	     "\tvideo path: %s\n"
	     "\tresolution: %dx%d\n"
	     "\tflip: %d\n"
	     "\tfps: %0.2f (interval: %lld)\n"
	     "\tformat: %s\n"
	     "\tbuffering: %s",
	     obs_source_get_name(source), (const char *)name_utf8, (const char *)path_utf8, videoConfig.cx,
	     videoConfig.cyAbs, (int)videoConfig.cyFlip, fps, videoConfig.frameInterval, formatName->array,
	     obs_source_async_unbuffered(source) ? "disabled" : "enabled");

	return true;
}

bool MediaFoundationSourceInput::UpdateVideoProperties(obs_data_t *settings)
{
	OBSDataArrayAutoRelease cca = obs_data_get_array(settings, "CameraControl");

	if (cca) {
		std::vector<MediaFoundationVideoDeviceProperty> properties;
		const auto count = obs_data_array_count(cca);

		for (size_t i = 0; i < count; i++) {
			OBSDataAutoRelease item = obs_data_array_item(cca, i);
			if (!item) {
				continue;
			}

			MediaFoundationVideoDeviceProperty prop{};
			prop.property = static_cast<long>(obs_data_get_int(item, "property"));
			prop.flags = static_cast<long>(obs_data_get_int(item, "flags"));
			prop.val = static_cast<long>(obs_data_get_int(item, "val"));
			properties.push_back(prop);
		}
	}

	OBSDataArrayAutoRelease vpaa = obs_data_get_array(settings, "VideoProcAmp");

	if (vpaa) {
		std::vector<MediaFoundationVideoDeviceProperty> properties;
		const auto count = obs_data_array_count(vpaa);

		for (size_t i = 0; i < count; i++) {
			OBSDataAutoRelease item = obs_data_array_item(vpaa, i);
			if (!item) {
				continue;
			}

			MediaFoundationVideoDeviceProperty prop{};
			prop.property = static_cast<long>(obs_data_get_int(item, "property"));
			prop.flags = static_cast<long>(obs_data_get_int(item, "flags"));
			prop.val = static_cast<long>(obs_data_get_int(item, "val"));
			properties.push_back(prop);
		}
	}

	return true;
}

void MediaFoundationSourceInput::SaveVideoProperties()
{
	OBSDataAutoRelease settings = obs_source_get_settings(source);
	if (!settings) {
		SetEvent(saved_event);
		return;
	}

	std::vector<MediaFoundationVideoDeviceProperty> properties;
	OBSDataArrayAutoRelease ccp = obs_data_array_create();

	obs_data_set_array(settings, "CameraControl", ccp);
	properties.clear();

	OBSDataArrayAutoRelease vpap = obs_data_array_create();

	obs_data_set_array(settings, "VideoProcAmp", vpap);

	SetEvent(saved_event);
}

void MediaFoundationSourceInput::SetActive(bool active_)
{
	obs_data_t *settings = obs_source_get_settings(source);
	QueueAction(active_ ? MFCapture::Action::Activate : MFCapture::Action::Deactivate);
	obs_data_set_bool(settings, "active", active_);
	active = active_;
	obs_data_release(settings);
}

enum video_colorspace MediaFoundationSourceInput::GetColorSpace(obs_data_t *settings) const
{
	const char *space = obs_data_get_string(settings, MFCapture::kColorSpace.data());

	if (astrcmpi(space, "709") == 0) {
		return VIDEO_CS_709;
	}

	if (astrcmpi(space, "601") == 0) {
		return VIDEO_CS_601;
	}

	if (astrcmpi(space, "2100PQ") == 0) {
		return VIDEO_CS_2100_PQ;
	}

	if (astrcmpi(space, "2100HLG") == 0) {
		return VIDEO_CS_2100_HLG;
	}

	return VIDEO_CS_DEFAULT;
}

enum video_range_type MediaFoundationSourceInput::GetColorRange(obs_data_t *settings) const
{
	const char *range = obs_data_get_string(settings, MFCapture::kColorRange.data());

	if (astrcmpi(range, "full") == 0) {
		return VIDEO_RANGE_FULL;
	}
	if (astrcmpi(range, "partial") == 0) {
		return VIDEO_RANGE_PARTIAL;
	}
	return VIDEO_RANGE_DEFAULT;
}

bool MediaFoundationSourceInput::Activate(obs_data_t *settings)
{
	if (mfcaptureDevice) {
		MF_Stop(mfcaptureDevice);
		MF_Destroy(mfcaptureDevice);
		mfcaptureDevice = nullptr;
	}

	if (!UpdateVideoConfig(settings)) {
		blog(LOG_WARNING, "%s: Video configuration failed", obs_source_get_name(source));
		return false;
	}

	if (!UpdateVideoProperties(settings)) {
		blog(LOG_WARNING, "%s: Setting video device properties failed", obs_source_get_name(source));
	}

	colorSpace = GetColorSpace(settings);
	rangeSetting = GetColorRange(settings);
	// Format, range and color space are set with the first frame, see OnVideoData.
	frame.format = VIDEO_FORMAT_NONE;

	return true;
}

void MediaFoundationSourceInput::Deactivate()
{
	if (mfcaptureDevice) {
		MF_Stop(mfcaptureDevice);
		MF_Destroy(mfcaptureDevice);
		mfcaptureDevice = nullptr;
	}
	obs_source_output_video2(source, nullptr);
}
