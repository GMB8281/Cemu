#include "Common/precompiled.h"
#include "Cafe/OS/common/OSCommon.h"
#include "camera.h"
#include "Cafe/OS/RPL/rpl.h"
#include "Cafe/OS/libs/coreinit/coreinit_Alarm.h"
#include "Cafe/OS/libs/coreinit/coreinit_Time.h"
#include "Cafe/HW/Espresso/PPCCallback.h"
#include "Common/CafeStaticVar.h"
#include "util/RemoteGamepad/RemoteGamepadServer.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include <libyuv/convert.h>
#include <libyuv/convert_from.h>

namespace camera
{
	constinit COSStaticData s_camStaticData;

	struct CAMInitInfo_t
	{
		/* +0x00 */ uint32be ukn00;
		/* +0x04 */ uint32be width;
		/* +0x08 */ uint32be height;
		
		/* +0x0C */ uint32be workMemorySize;
		/* +0x10 */ MEMPTR<void> workMemory;

		/* +0x14 */ uint32be handlerFuncPtr;

		/* +0x18 */ uint32be ukn18;
		/* +0x1C */ uint32be fps;

		/* +0x20 */ uint32be ukn20;
	};

	struct CAMTargetSurface 
	{
		/* +0x00 */ uint32be surfaceSize;
		/* +0x04 */ MEMPTR<void> surfacePtr;
		/* +0x08 */ uint32be width;
		/* +0x0C */ uint32be height;
		/* +0x10 */ uint32be pitch;
		/* +0x14 */ uint32be alignment;
		/* +0x18 */ uint32be tileMode;
		/* +0x1C */ uint32be pixelFormat;
	};

	struct CAMCallbackParam 
	{
		// type 0 - frame decoded | field1 - imagePtr, field2 - imageSize, field3 - ukn (0)
		// type 1 - ???


		/* +0x0 */ uint32be type; // 0 -> Frame decoded
		/* +0x4 */ uint32be field1;
		/* +0x8 */ uint32be field2;
		/* +0xC */ uint32be field3;
	};


	#define CAM_ERROR_SUCCESS			0
	#define CAM_ERROR_INVALID_HANDLE		-8

	std::vector<struct CameraInstance*> g_table_cameraHandles;
	std::vector<struct CameraInstance*> g_activeCameraInstances;
	std::recursive_mutex g_mutex_camera;
	std::atomic_int g_cameraCounter{ 0 };
	CafeStaticVar<coreinit::OSAlarm_t, 1> g_alarm_camera{s_camStaticData};
	CafeStaticVar<CAMCallbackParam, 1> g_cameraHandlerParam{s_camStaticData};

	CameraInstance* GetCameraInstanceByHandle(sint32 camHandle)
	{
		std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
		if (camHandle <= 0)
			return nullptr;
		camHandle -= 1;
		if (camHandle >= g_table_cameraHandles.size())
			return nullptr;
		return g_table_cameraHandles[camHandle];
	}

	struct CameraInstance 
	{
		CameraInstance(uint32 frameWidth, uint32 frameHeight, MPTR handlerFunc) : width(frameWidth), height(frameHeight), handlerFunc(handlerFunc) { AcquireHandle(); };
		~CameraInstance() { if (isOpen) { CloseCam(); } ReleaseHandle(); };

		sint32 handle{ 0 };
		uint32 width;
		uint32 height;
		bool isOpen{false};
		std::queue<CAMTargetSurface> queue_targetSurfaces;
		MPTR handlerFunc;

		bool OpenCam()
		{
			if (isOpen)
				return false;
			isOpen = true;
			g_activeCameraInstances.push_back(this);
			return true;
		}

		bool CloseCam()
		{
			if (!isOpen)
				return false;
			isOpen = false;
			vectorRemoveByValue(g_activeCameraInstances, this);
			return true;
		}

		void QueueTargetSurface(CAMTargetSurface* targetSurface)
		{
			std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
			cemu_assert_debug(queue_targetSurfaces.size() < 100); // check for sane queue length
			queue_targetSurfaces.push(*targetSurface);
		}

	private:
		void AcquireHandle()
		{
			std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
			for (uint32 i = 0; i < g_table_cameraHandles.size(); i++)
			{
				if (g_table_cameraHandles[i] == nullptr)
				{
					g_table_cameraHandles[i] = this;
					this->handle = i + 1;
					return;
				}
			}
			this->handle = (sint32)(g_table_cameraHandles.size() + 1);
			g_table_cameraHandles.push_back(this);
		}

		void ReleaseHandle()
		{
			for (uint32 i = 0; i < g_table_cameraHandles.size(); i++)
			{
				if (g_table_cameraHandles[i] == this)
				{
					g_table_cameraHandles[i] = nullptr;
					return;
				}
			}
			cemu_assert_debug(false);
		}
	};

	sint32 CAMGetMemReq(void* ukn)
	{
		return 1 * 1024; // always return 1KB
	}

	sint32 CAMCheckMemSegmentation(void* base, uint32 size)
	{
		return CAM_ERROR_SUCCESS; // always return success
	}


// Camera.rpl contract: linear NV12, 640x480, 768-byte pitch (wut:
// CAMERA_WIDTH / CAMERA_HEIGHT / CAMERA_PITCH). The surface is contiguous:
// Y occupies pitch*height bytes, immediately followed by interleaved UV.
constexpr int kCamWidth = 640;
constexpr int kCamHeight = 480;
constexpr int kCamPitch = 768;
constexpr size_t kCamSurfaceSize = static_cast<size_t>(kCamPitch) * kCamHeight * 3 / 2;

static void FeedRemoteCameraSurface(const CAMTargetSurface& targetSurface)
{
	std::shared_ptr<const std::vector<uint8_t>> rgb;
	int sourceWidth = 0;
	int sourceHeight = 0;
	uint64 generation = 0;
	if (!RemoteGamepadServer::Get().GetCameraFrame(rgb, sourceWidth, sourceHeight, generation))
		return;

	// The remote client normalizes every frame to 640x480 RGB888.
	if (!rgb || sourceWidth != kCamWidth || sourceHeight != kCamHeight ||
		rgb->size() != static_cast<size_t>(kCamWidth) * kCamHeight * 3)
		return;

	const uint32 surfaceSize = targetSurface.surfaceSize.value();
	const uint32 tileMode = targetSurface.tileMode.value();
	const uint32 pixelFormat = targetSurface.pixelFormat.value();

	// Camera.rpl's CAMSurface contract: linear NV12, tileMode=0, pixelFormat=0.
	if (tileMode != 0 || pixelFormat != 0)
	{
		cemuLog_logDebugOnce(LogType::Force,
			"Remote GamePad camera: unsupported CAM surface layout (tileMode={}, pixelFormat={})",
			tileMode, pixelFormat);
		return;
	}
	if (surfaceSize < kCamSurfaceSize || targetSurface.surfacePtr.IsNull())
	{
		cemuLog_logDebugOnce(LogType::Force,
			"Remote GamePad camera: invalid surface allocation (size={}, required={})",
			surfaceSize, kCamSurfaceSize);
		return;
	}
	auto* destination = static_cast<uint8_t*>(
		memory_getPointerFromVirtualOffset(targetSurface.surfacePtr.GetMPTR()));
	if (!destination)
		return;

	// CAMUpdate60 runs at 60 Hz while the phone camera produces only 12-15
	// unique frames. Convert each incoming frame once, then memcpy the cached
	// NV12 surface for the remaining callbacks. libyuv handles both RGB->I420
	// and I420->NV12 so chroma order/siting cannot drift.
	static std::mutex s_cacheMutex;
	static std::shared_ptr<const std::vector<uint8_t>> s_cachedSource;
	static uint64 s_cachedGeneration = 0;
	static std::vector<uint8_t> s_cachedNv12;
	static thread_local std::vector<uint8_t> s_i420;

	std::lock_guard cacheLock(s_cacheMutex);
	if (s_cachedSource != rgb || s_cachedGeneration != generation)
	{
		constexpr size_t ySize = static_cast<size_t>(kCamWidth) * kCamHeight;
		s_i420.resize(ySize * 3 / 2);
		auto* srcY = s_i420.data();
		auto* srcU = srcY + ySize;
		auto* srcV = srcU + ySize / 4;
		if (!RemoteGamepad::ConvertRgb24ToI420(rgb->data(), kCamWidth, kCamHeight,
			srcY, kCamWidth, srcU, kCamWidth / 2, srcV, kCamWidth / 2))
			return;

		s_cachedNv12.assign(kCamSurfaceSize, 0);
		auto* dstY = s_cachedNv12.data();
		auto* dstUv = dstY + static_cast<size_t>(kCamPitch) * kCamHeight;
		// Neutral chroma (128) so the pitch padding never turns green.
		std::memset(dstUv, 128, static_cast<size_t>(kCamPitch) * (kCamHeight / 2));
		if (libyuv::I420ToNV12(srcY, kCamWidth, srcU, kCamWidth / 2, srcV, kCamWidth / 2,
			dstY, kCamPitch, dstUv, kCamPitch, kCamWidth, kCamHeight) != 0)
			return;

		// Replicate the last valid column into the pitch padding (pitch > width).
		for (int row = 0; row < kCamHeight; ++row)
		{
			uint8_t* line = dstY + static_cast<size_t>(row) * kCamPitch;
			std::memset(line + kCamWidth, line[kCamWidth - 1], kCamPitch - kCamWidth);
		}
		for (int row = 0; row < kCamHeight / 2; ++row)
		{
			uint8_t* line = dstUv + static_cast<size_t>(row) * kCamPitch;
			for (int x = kCamWidth; x + 1 < kCamPitch; x += 2)
			{
				line[x] = line[kCamWidth - 2];
				line[x + 1] = line[kCamWidth - 1];
			}
		}
		s_cachedSource = rgb;
		s_cachedGeneration = generation;
	}
	std::memcpy(destination, s_cachedNv12.data(), kCamSurfaceSize);
}

	void ppcCAMUpdate60(PPCInterpreter_t* hCPU)
	{
		// update all open camera instances
		size_t numCamInstances = g_activeCameraInstances.size();
		//for (auto& itr : g_activeCameraInstances)
		for(size_t i=0; i<numCamInstances; i++)
		{
			std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
			if (i >= g_activeCameraInstances.size())
				break;
			CameraInstance* camInstance = g_activeCameraInstances[i];
			// todo - handle 30 / 60 FPS
			if (camInstance->queue_targetSurfaces.empty())
				continue;
			auto& targetSurface = camInstance->queue_targetSurfaces.front();
			FeedRemoteCameraSurface(targetSurface);
			g_cameraHandlerParam->type = 0;
			g_cameraHandlerParam->field1 = targetSurface.surfacePtr.GetMPTR();
			g_cameraHandlerParam->field2 = targetSurface.surfaceSize;
			g_cameraHandlerParam->field3 = 0;
			cemu_assert_debug(camInstance->handlerFunc != MPTR_NULL);
			camInstance->queue_targetSurfaces.pop();
			_lock.unlock();
			PPCCoreCallback(camInstance->handlerFunc, g_cameraHandlerParam.GetPtr());
		}
		osLib_returnFromFunction(hCPU, 0);
	}


	sint32 CAMInit(uint32 cameraId, CAMInitInfo_t* camInitInfo, uint32be* error)
	{
		CameraInstance* camInstance = new CameraInstance(camInitInfo->width, camInitInfo->height, camInitInfo->handlerFuncPtr);
		*error = 0; // Hunter's Trophy 2 will fail to boot if we don't set this
		std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
		if (g_cameraCounter == 0)
		{
			coreinit::OSCreateAlarm(g_alarm_camera.GetPtr());
			coreinit::OSSetPeriodicAlarm(g_alarm_camera.GetPtr(), coreinit::OSGetTime(), (uint64)ESPRESSO_TIMER_CLOCK / 60ull, RPLLoader_MakePPCCallable(ppcCAMUpdate60));
		}
		g_cameraCounter++;

		return camInstance->handle;
	}

	sint32 CAMExit(sint32 camHandle)
	{
		CameraInstance* camInstance = GetCameraInstanceByHandle(camHandle);
		if (!camInstance)
			return CAM_ERROR_INVALID_HANDLE;
		CAMClose(camHandle);
		delete camInstance;

		std::unique_lock<std::recursive_mutex> _lock(g_mutex_camera);
		g_cameraCounter--;
		if (g_cameraCounter == 0)
			coreinit::OSCancelAlarm(g_alarm_camera.GetPtr());
		return CAM_ERROR_SUCCESS;
	}

	sint32 CAMOpen(sint32 camHandle)
	{
		CameraInstance* camInstance = GetCameraInstanceByHandle(camHandle);
		if (!camInstance)
			return CAM_ERROR_INVALID_HANDLE;
		camInstance->OpenCam();
		return CAM_ERROR_SUCCESS;
	}

	sint32 CAMClose(sint32 camHandle)
	{
		CameraInstance* camInstance = GetCameraInstanceByHandle(camHandle);
		if (!camInstance)
			return CAM_ERROR_INVALID_HANDLE;
		camInstance->CloseCam();
		return CAM_ERROR_SUCCESS;
	}

	sint32 CAMSubmitTargetSurface(sint32 camHandle, CAMTargetSurface* targetSurface)
	{
		CameraInstance* camInstance = GetCameraInstanceByHandle(camHandle);
		if (!camInstance)
			return CAM_ERROR_INVALID_HANDLE;
		
		camInstance->QueueTargetSurface(targetSurface);

		return CAM_ERROR_SUCCESS;
	}

	void reset()
	{
		g_cameraCounter = 0;
	}

	class : public COSModule
	{
		public:
		std::string_view GetName() override
		{
			return "camera";
		}

		void RPLUnmapped() override
		{
			coreinit::OSCancelAlarm(g_alarm_camera.GetPtr());
			s_camStaticData.Deallocate();
		}

		void RPLMapped() override
		{
			s_camStaticData.Allocate();
			cafeExportRegister("camera", CAMGetMemReq, LogType::Placeholder);
			cafeExportRegister("camera", CAMCheckMemSegmentation, LogType::Placeholder);
			cafeExportRegister("camera", CAMInit, LogType::Placeholder);
			cafeExportRegister("camera", CAMExit, LogType::Placeholder);
			cafeExportRegister("camera", CAMOpen, LogType::Placeholder);
			cafeExportRegister("camera", CAMClose, LogType::Placeholder);
			cafeExportRegister("camera", CAMSubmitTargetSurface, LogType::Placeholder);
		};

		void rpl_entry(uint32 moduleHandle, coreinit::RplEntryReason reason) override
		{
			if (reason == coreinit::RplEntryReason::Loaded)
			{
				reset();
			}
			else if (reason == coreinit::RplEntryReason::Unloaded)
			{
				// todo
			}
		}
	}s_COScameraModule;

	COSModule* GetModule()
	{
		return &s_COScameraModule;
	}
}

