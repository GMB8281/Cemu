#include "Common/precompiled.h"
#include "util/RemoteGamepad/RemoteGamepadServer.h"
#include "config/CemuConfig.h"

#include <boost/asio.hpp>
#include <wels/codec_api.h>
#include <libyuv/convert.h>
#include <libyuv/convert_argb.h>
#include <libyuv/scale.h>
#include <rapidjson/document.h>
#include <rapidjson/error/en.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <cctype>
#include <cstdint>
#include <cmath>
#include <cstring>
#include <deque>
#include <random>
#include <sstream>
#include <string_view>
#include <vector>

namespace RemoteGamepad
{
bool ConvertRgb24ToI420(const std::uint8_t* rgb, int width, int height,
	std::uint8_t* y, int strideY, std::uint8_t* u, int strideU,
	std::uint8_t* v, int strideV)
{
	if (!rgb || width < 2 || height < 2 || (width & 1) != 0 || (height & 1) != 0)
		return false;
	static thread_local std::vector<std::uint8_t> rgba;
	rgba.resize(static_cast<size_t>(width) * height * 4);
	const size_t pixelCount = static_cast<size_t>(width) * height;
	for (size_t i = 0; i < pixelCount; ++i)
	{
		rgba[i * 4 + 0] = rgb[i * 3 + 0];
		rgba[i * 4 + 1] = rgb[i * 3 + 1];
		rgba[i * 4 + 2] = rgb[i * 3 + 2];
		rgba[i * 4 + 3] = 255;
	}
	return libyuv::ABGRToI420(rgba.data(), width * 4,
		y, strideY, u, strideU, v, strideV, width, height) == 0;
}
}

namespace
{
namespace asio = boost::asio;
using Tcp = asio::ip::tcp;
using Udp = asio::ip::udp;

enum class ApiReturnCode : int
{
    AlreadyConnected = 0,
    NotPaired = 1,
    InvalidPin = 2,
    Unknown = 3,
    Paired = 4,
    Connected = 5,
};

constexpr int ApiCode(ApiReturnCode code)
{
    return static_cast<int>(code);
}

std::string MakeApiError(ApiReturnCode code, std::string_view status, std::string_view message)
{
    // All current status/message values passed here are compile-time protocol constants.
    return fmt::format("{{\"return_code\":{},\"status\":\"{}\",\"message\":\"{}\"}}",
        ApiCode(code), status, message);
}

constexpr std::uint16_t kDefaultHttpPort = 26760;
constexpr std::uint16_t kDefaultUdpPort = 26761;
constexpr size_t kMaxHttpHeaderBytes = 16 * 1024;
// 854x480@60 does not need 24 Mbit/s. Keeping the target around 8 Mbit/s
// avoids filling a modest 5 GHz/2.4 GHz LAN uplink with oversized frames.
constexpr int kVideoBitrate = 8000000;
constexpr int kVideoMaxBitrate = 12000000;
constexpr size_t kMaxUdpPacketBytes = 1500;
constexpr auto kInputTimeout = std::chrono::milliseconds(250);
// Keep the exclusive remote-controller slot reserved during short Wi-Fi
// interruptions. Input samples are neutralized after kInputTimeout, but the
// emulated DRC is not reported disconnected until this longer grace expires.
constexpr auto kConnectionTimeout = std::chrono::seconds(5);
constexpr auto kCameraTimeout = std::chrono::milliseconds(750);
// A 60 Hz frame period is 16,666.67 us; a 16,667 us threshold can
// reject frames at the nominal refresh cadence. Keep a small safety margin.
constexpr auto kVideoFrameInterval = std::chrono::microseconds(16000);
// While no new DRC frame is produced we still have to write something, otherwise
// a disconnected client is never detected and the stream slot stays busy (409).
constexpr auto kStreamHeartbeatInterval = std::chrono::milliseconds(400);

constexpr std::string_view kStreamHeartbeat =
	"--cemu-frame\r\n"
	"Content-Type: text/plain\r\n"
	"Content-Length: 2\r\n"
	"X-Cemu-Heartbeat: 1\r\n"
	"\r\n"
	"ok\r\n";

std::string MakeRandomHex(size_t byteCount)
{
	static std::mutex randomMutex;
	static std::random_device randomDevice;
	static constexpr char kHex[] = "0123456789abcdef";
	std::lock_guard lock(randomMutex);
	std::string result;
	result.reserve(byteCount * 2);
	for (size_t i = 0; i < byteCount; ++i)
	{
		const auto value = static_cast<std::uint8_t>(randomDevice());
		result.push_back(kHex[value >> 4]);
		result.push_back(kHex[value & 0x0f]);
	}
	return result;
}

std::string MakePairingPin()
{
	static std::mutex randomMutex;
	static std::random_device randomDevice;
	std::lock_guard lock(randomMutex);
	std::uniform_int_distribution<unsigned> distribution(0, 999999);
	return fmt::format("{:06}", distribution(randomDevice));
}

int HexDigit(char value)
{
	if (value >= '0' && value <= '9') return value - '0';
	if (value >= 'a' && value <= 'f') return value - 'a' + 10;
	if (value >= 'A' && value <= 'F') return value - 'A' + 10;
	return -1;
}

std::string UrlDecode(std::string_view value)
{
	std::string decoded;
	decoded.reserve(value.size());
	for (size_t i = 0; i < value.size(); ++i)
	{
		if (value[i] == '+' )
			decoded.push_back(' ');
		else if (value[i] == '%' && i + 2 < value.size())
		{
			const int high = HexDigit(value[i + 1]);
			const int low = HexDigit(value[i + 2]);
			if (high >= 0 && low >= 0)
			{
				decoded.push_back(static_cast<char>((high << 4) | low));
				i += 2;
			}
			else
				decoded.push_back(value[i]);
		}
		else
			decoded.push_back(value[i]);
	}
	return decoded;
}

std::string QueryValue(std::string_view path, std::string_view key)
{
	const auto question = path.find('?');
	if (question == std::string_view::npos)
		return {};
	path.remove_prefix(question + 1);
	while (!path.empty())
	{
		const auto amp = path.find('&');
		const auto part = path.substr(0, amp);
		const auto equal = part.find('=');
		if (equal != std::string_view::npos && part.substr(0, equal) == key)
			return UrlDecode(part.substr(equal + 1));
		if (amp == std::string_view::npos)
			break;
		path.remove_prefix(amp + 1);
	}
	return {};
}

bool ReadNumber(const rapidjson::Value& object, const char* name, float& result)
{
	if (!object.IsObject() || !object.HasMember(name) || !object[name].IsNumber())
		return false;
	const double value = object[name].GetDouble();
	if (!std::isfinite(value))
		return false;
	result = static_cast<float>(std::clamp(value, -1000000.0, 1000000.0));
	return true;
}

bool ReadBool(const rapidjson::Value& object, const char* name, bool& result)
{
	if (!object.IsObject() || !object.HasMember(name) || !object[name].IsBool())
		return false;
	result = object[name].GetBool();
	return true;
}

template <size_t N>
bool ReadFloatArray(const rapidjson::Value& object, const char* name, std::array<float, N>& result)
{
	if (!object.IsObject() || !object.HasMember(name) || !object[name].IsArray() || object[name].Size() != N)
		return false;
	for (rapidjson::SizeType i = 0; i < N; ++i)
	{
		if (!object[name][i].IsNumber())
			return false;
		const double value = object[name][i].GetDouble();
		if (!std::isfinite(value))
			return false;
		result[i] = static_cast<float>(std::clamp(value, -1000000.0, 1000000.0));
	}
	return true;
}

std::string GetLanAddress(asio::io_context& io)
{
	boost::system::error_code ec;
	Udp::socket routeSocket(io);
	routeSocket.open(Udp::v4(), ec);
	if (!ec)
	{
		// UDP connect only selects the route; it does not send a packet.
		routeSocket.connect(Udp::endpoint(asio::ip::make_address_v4("192.0.2.1"), 9), ec);
		if (!ec)
		{
			const auto local = routeSocket.local_endpoint(ec);
			if (!ec && !local.address().is_unspecified())
				return local.address().to_string();
		}
	}
	Tcp::resolver resolver(io);
	auto endpoints = resolver.resolve(asio::ip::host_name(), "", ec);
	if (!ec)
	{
		for (const auto& endpoint : endpoints)
		{
			if (endpoint.endpoint().address().is_v4() && !endpoint.endpoint().address().is_loopback())
				return endpoint.endpoint().address().to_string();
		}
	}
	return "127.0.0.1";
}

constexpr int kGamePadVideoWidth = RemoteGamepad::kVideoWidth;
constexpr int kGamePadVideoHeight = RemoteGamepad::kVideoHeight;


class H264Encoder
{
public:
	H264Encoder() = default;
	H264Encoder(const H264Encoder&) = delete;
	H264Encoder& operator=(const H264Encoder&) = delete;

	~H264Encoder()
	{
		Reset();
	}

	void Reset()
	{
		if (m_encoder)
		{
			m_encoder->Uninitialize();
			WelsDestroySVCEncoder(m_encoder);
			m_encoder = nullptr;
		}
		m_timestamp = 0;
		m_yuv.clear();
	}

	void ForceKeyFrame()
	{
		if (m_encoder)
			m_encoder->ForceIntraFrame(true);
	}

	bool Encode(const std::vector<std::uint8_t>& pixels, int sourceWidth, int sourceHeight, bool rgbaInput,
		std::vector<std::uint8_t>& accessUnit)
	{
		accessUnit.clear();
		if (sourceWidth < 2 || sourceHeight < 2 || sourceWidth > 1920 || sourceHeight > 1080 ||
			(sourceWidth & 1) != 0 || (sourceHeight & 1) != 0 ||
			pixels.size() != static_cast<size_t>(sourceWidth) * sourceHeight * (rgbaInput ? 4 : 3))
			return false;

		if (!m_encoder && !Initialize())
			return false;

		// Vulkan readback already contains RGBA8. Convert it directly to I420 on
		// the encoder worker, avoiding a render-thread RGBA->RGB copy followed by
		// another RGB->I420 conversion. OpenGL/Metal continue to submit RGB.
		if (rgbaInput)
		{
			if (sourceWidth != kGamePadVideoWidth || sourceHeight != kGamePadVideoHeight ||
				!ConvertRgbaToGamePadI420(pixels))
				return false;
		}
		else if (!ConvertRgbToGamePadI420(pixels, sourceWidth, sourceHeight))
			return false;

		SSourcePicture source{};
		source.iColorFormat = videoFormatI420;
		source.iPicWidth = kGamePadVideoWidth;
		source.iPicHeight = kGamePadVideoHeight;
		source.iStride[0] = kGamePadVideoWidth;
		source.iStride[1] = kGamePadVideoWidth / 2;
		source.iStride[2] = kGamePadVideoWidth / 2;
		source.pData[0] = m_yuv.data();
		source.pData[1] = source.pData[0] + static_cast<size_t>(kGamePadVideoWidth) * kGamePadVideoHeight;
		source.pData[2] = source.pData[1] + static_cast<size_t>(kGamePadVideoWidth / 2) * (kGamePadVideoHeight / 2);
		source.uiTimeStamp = (m_timestamp++ * 1000) / 60;

		SFrameBSInfo encoded{};
		const int result = m_encoder->EncodeFrame(&source, &encoded);
		if (result != cmResultSuccess || encoded.eFrameType == videoFrameTypeSkip || encoded.iFrameSizeInBytes <= 0)
			return result == cmResultSuccess;

		accessUnit.reserve(static_cast<size_t>(encoded.iFrameSizeInBytes));
		for (int layer = 0; layer < encoded.iLayerNum; ++layer)
		{
			const SLayerBSInfo& layerInfo = encoded.sLayerInfo[layer];
			if (!layerInfo.pBsBuf || !layerInfo.pNalLengthInByte || layerInfo.iNalCount <= 0)
				continue;

			size_t layerBytes = 0;
			for (int nal = 0; nal < layerInfo.iNalCount; ++nal)
			{
				if (layerInfo.pNalLengthInByte[nal] > 0)
					layerBytes += static_cast<size_t>(layerInfo.pNalLengthInByte[nal]);
			}
			if (layerBytes != 0)
				accessUnit.insert(accessUnit.end(), layerInfo.pBsBuf, layerInfo.pBsBuf + layerBytes);
		}
		return !accessUnit.empty();
	}

private:
	bool ConvertRgbaToGamePadI420(const std::vector<std::uint8_t>& rgba)
	{
		const size_t pixelCount = static_cast<size_t>(kGamePadVideoWidth) * kGamePadVideoHeight;
		if (rgba.size() != pixelCount * 4)
			return false;
		m_yuv.resize(pixelCount * 3 / 2);
		auto* y = m_yuv.data();
		auto* u = y + pixelCount;
		auto* v = u + pixelCount / 4;
		// Vulkan copies VK_FORMAT_R8G8B8A8_* to [R, G, B, A] bytes.
		// On little-endian libyuv this memory layout is ABGR, not RGBA.
		return libyuv::ABGRToI420(rgba.data(), kGamePadVideoWidth * 4,
			y, kGamePadVideoWidth, u, kGamePadVideoWidth / 2, v, kGamePadVideoWidth / 2,
			kGamePadVideoWidth, kGamePadVideoHeight) == 0;
	}

	bool Initialize()
	{
		ISVCEncoder* encoder = nullptr;
		if (WelsCreateSVCEncoder(&encoder) != 0 || !encoder)
			return false;

		SEncParamExt params{};
		if (encoder->GetDefaultParams(&params) != cmResultSuccess)
		{
			WelsDestroySVCEncoder(encoder);
			return false;
		}

		params.iUsageType = SCREEN_CONTENT_REAL_TIME;
		params.iPicWidth = kGamePadVideoWidth;
		params.iPicHeight = kGamePadVideoHeight;
		params.iTargetBitrate = kVideoBitrate;
		params.iMaxBitrate = kVideoMaxBitrate;
		params.fMaxFrameRate = 60.0f;
		params.iRCMode = RC_BITRATE_MODE;
		params.iTemporalLayerNum = 1;
		params.iSpatialLayerNum = 1;
		params.uiIntraPeriod = 120;
		params.iNumRefFrame = 1;
		params.iComplexityMode = LOW_COMPLEXITY;
		// 854x480 is a small frame: four encoder workers are sufficient and
		// leave CPU time available for the emulated game and render thread.
		params.iMultipleThreadIdc = 4;
		params.bEnableFrameSkip = false;
		params.bEnableDenoise = false;
		params.bEnableSceneChangeDetect = false;
		params.sSpatialLayers[0].iVideoWidth = kGamePadVideoWidth;
		params.sSpatialLayers[0].iVideoHeight = kGamePadVideoHeight;
		params.sSpatialLayers[0].fFrameRate = 60.0f;
		params.sSpatialLayers[0].iSpatialBitrate = kVideoBitrate;
		params.sSpatialLayers[0].iMaxSpatialBitrate = kVideoMaxBitrate;
		params.sSpatialLayers[0].uiProfileIdc = PRO_BASELINE;

		if (encoder->InitializeExt(&params) != cmResultSuccess)
		{
			WelsDestroySVCEncoder(encoder);
			return false;
		}

		m_encoder = encoder;
		m_yuv.resize(static_cast<size_t>(kGamePadVideoWidth) * kGamePadVideoHeight * 3 / 2);
		return true;
	}

	bool ConvertRgbToGamePadI420(const std::vector<std::uint8_t>& rgb, int sourceWidth, int sourceHeight)
	{
		auto* targetY = m_yuv.data();
		const size_t targetYSize = static_cast<size_t>(kGamePadVideoWidth) * kGamePadVideoHeight;
		auto* targetU = targetY + targetYSize;
		auto* targetV = targetU + targetYSize / 4;

		if (sourceWidth == kGamePadVideoWidth && sourceHeight == kGamePadVideoHeight)
		{
			return RemoteGamepad::ConvertRgb24ToI420(rgb.data(), sourceWidth, sourceHeight,
				targetY, kGamePadVideoWidth,
				targetU, kGamePadVideoWidth / 2,
				targetV, kGamePadVideoWidth / 2);
		}

		const size_t sourceYSize = static_cast<size_t>(sourceWidth) * sourceHeight;
		static thread_local std::vector<std::uint8_t> sourceI420;
		sourceI420.resize(sourceYSize * 3 / 2);
		auto* sourceY = sourceI420.data();
		auto* sourceU = sourceY + sourceYSize;
		auto* sourceV = sourceU + sourceYSize / 4;
		if (!RemoteGamepad::ConvertRgb24ToI420(rgb.data(), sourceWidth, sourceHeight,
			sourceY, sourceWidth, sourceU, sourceWidth / 2, sourceV, sourceWidth / 2))
			return false;

		// Center crop to the DRC's 16:9 aspect ratio. All crop coordinates are
		// even so the I420 chroma planes stay correctly aligned.
		int cropWidth = sourceWidth;
		int cropHeight = sourceHeight;
		if (static_cast<std::int64_t>(sourceWidth) * kGamePadVideoHeight >
			static_cast<std::int64_t>(sourceHeight) * kGamePadVideoWidth)
		{
			cropWidth = static_cast<int>(static_cast<std::int64_t>(sourceHeight) *
				kGamePadVideoWidth / kGamePadVideoHeight);
		}
		else
		{
			cropHeight = static_cast<int>(static_cast<std::int64_t>(sourceWidth) *
				kGamePadVideoHeight / kGamePadVideoWidth);
		}
		cropWidth = std::max(2, cropWidth & ~1);
		cropHeight = std::max(2, cropHeight & ~1);
		const int cropLeft = std::max(0, ((sourceWidth - cropWidth) / 2) & ~1);
		const int cropTop = std::max(0, ((sourceHeight - cropHeight) / 2) & ~1);
		const auto* cropY = sourceY + static_cast<size_t>(cropTop) * sourceWidth + cropLeft;
		const auto* cropU = sourceU + static_cast<size_t>(cropTop / 2) * (sourceWidth / 2) + cropLeft / 2;
		const auto* cropV = sourceV + static_cast<size_t>(cropTop / 2) * (sourceWidth / 2) + cropLeft / 2;

		return libyuv::I420Scale(cropY, sourceWidth,
			cropU, sourceWidth / 2,
			cropV, sourceWidth / 2,
			cropWidth, cropHeight,
			targetY, kGamePadVideoWidth,
			targetU, kGamePadVideoWidth / 2,
			targetV, kGamePadVideoWidth / 2,
			kGamePadVideoWidth, kGamePadVideoHeight, libyuv::kFilterBilinear) == 0;
	}

	ISVCEncoder* m_encoder = nullptr;
	std::uint64_t m_timestamp = 0;
	std::vector<std::uint8_t> m_yuv;
};

void WriteHttpResponse(Tcp::socket& socket, int status, std::string_view reason, std::string_view contentType,
	std::string_view body, std::string_view extraHeaders = {})
{
	const std::string headers = fmt::format(
		"HTTP/1.1 {} {}\r\n"
		"Content-Type: {}\r\n"
		"Content-Length: {}\r\n"
		"Cache-Control: no-store\r\n"
		"Connection: close\r\n"
		"Access-Control-Allow-Origin: *\r\n"
		"{}"
		"\r\n",
		status, reason, contentType, body.size(), extraHeaders);
	boost::system::error_code ec;
	asio::write(socket, asio::buffer(headers), ec);
	if (!ec && !body.empty())
		asio::write(socket, asio::buffer(body.data(), body.size()), ec);
}
}

struct RemoteGamepadServer::Impl
{
	asio::io_context io;
	Tcp::acceptor acceptor{io};
	Udp::socket udpSocket{io};
	// Keep sends on a separate socket so the blocking receive loop and haptic
	// replies never operate concurrently on the same Asio socket object.
	Udp::socket udpSendSocket{io};

	std::atomic<bool> running{false};
	std::atomic<bool> stopping{false};
	std::atomic<bool> streaming{false};
	// Bumped whenever a new /stream client takes over or the server stops.
	// The previous writer thread observes it and releases the slot.
	std::atomic<std::uint64_t> streamGeneration{0};
	// Monotonic counter incremented for every successful /pair request, including
	// requests from devices that were already paired. UI dialogs use it to detect
	// completion without relying on the paired-device count changing.
	std::atomic<std::uint64_t> pairingGeneration{0};

	std::thread acceptThread;
	std::thread udpThread;
	std::thread encoderThread;

	mutable std::mutex sessionMutex;
	std::string pin;
	std::string serverId;
	std::uint16_t httpPort = 0;
	std::uint16_t udpPort = 0;
	struct PairedDevice
	{
		std::string id;
		std::string token;
		std::string name;
		std::int64_t lastConnectedUnix = 0;
	};
	std::vector<PairedDevice> pairedDevices;
	mutable std::mutex activeDeviceMutex;
	std::string activeDeviceId;
	std::chrono::steady_clock::time_point activeDeviceLastSeen{};

	mutable std::mutex inputMutex;
	RemoteGamepadInputState input;
	std::chrono::steady_clock::time_point lastInput{};
	std::uint32_t lastSequence = 0;
	bool haveSequence = false;

	mutable std::mutex cameraMutex;
	std::shared_ptr<const std::vector<std::uint8_t>> cameraRgb;
	int cameraWidth = 0;
	int cameraHeight = 0;
	std::uint64_t cameraGeneration = 0;
	std::chrono::steady_clock::time_point cameraUpdated{};

	std::mutex microphoneMutex;
	std::deque<std::int16_t> microphoneSamples;

	std::mutex peerMutex;
	Udp::endpoint pairedUdpEndpoint;
	bool hasPairedUdpEndpoint = false;
	bool rumbleActive = false;

	std::mutex frameMutex;
	std::condition_variable frameCv;
	std::vector<std::uint8_t> pendingFrame;
	bool pendingFrameIsRgba = false;
	int pendingWidth = 0;
	int pendingHeight = 0;
	std::uint64_t pendingSerial = 0;
	std::uint64_t encodedSerial = 0;
	std::chrono::steady_clock::time_point lastVideoCaptureRequest{};
	std::vector<std::uint8_t> latestH264;
	int latestH264Width = 0;
	int latestH264Height = 0;
	std::uint64_t latestH264Serial = 0;
	struct AudioPacket
	{
		std::vector<std::uint8_t> pcm;
		std::uint32_t sampleRate = 48000;
		std::uint8_t channels = 2;
	};
	// At 48 kHz each DRC block is 12 ms. Bound this queue to keep latency low
	// if the Wi-Fi link temporarily cannot sustain real-time audio.
	std::deque<AudioPacket> pendingAudio;
	std::atomic<bool> forceKeyFrame{true};

	struct ClientThread
	{
		std::thread thread;
		std::shared_ptr<std::atomic<bool>> finished;
	};
	std::mutex clientMutex;
	std::vector<std::shared_ptr<Tcp::socket>> activeSockets;
	std::vector<ClientThread> clientThreads;

	// Non-const: locks frameMutex. The public const wrapper works on a copy of
	// the shared_ptr, so it can call this freely.
	bool WantsVideoFrame()
	{
		if (!running.load() || !streaming.load())
			return false;
		std::lock_guard lock(frameMutex);
		const auto now = std::chrono::steady_clock::now();
		// Reserve a capture slot when the renderer asks for a frame. Previously
		// the gate was based on a timestamp updated only after the GPU
		// readback completes. That allowed every drawcall during the readback
		// latency to enqueue another identical capture and fill the ring.
		if (lastVideoCaptureRequest.time_since_epoch().count() != 0 &&
			now - lastVideoCaptureRequest < kVideoFrameInterval)
		{
			return false;
		}
		lastVideoCaptureRequest = now;
		return true;
	}

	void ReapFinishedClients()
	{
		std::vector<std::thread> finishedThreads;
		{
			std::lock_guard lock(clientMutex);
			for (auto it = clientThreads.begin(); it != clientThreads.end();)
			{
				if (it->finished->load())
				{
					finishedThreads.emplace_back(std::move(it->thread));
					it = clientThreads.erase(it);
				}
				else
					++it;
			}
		}
		for (auto& thread : finishedThreads)
			if (thread.joinable()) thread.join();
	}

	std::string FindDeviceId(std::string_view suppliedToken) const
	{
		std::lock_guard lock(sessionMutex);
		for (const auto& device : pairedDevices)
			if (!device.token.empty() && suppliedToken == device.token)
				return device.id;
		return {};
	}

	bool IsActiveDevice(std::string_view deviceId) const
	{
		std::lock_guard lock(activeDeviceMutex);
		return !deviceId.empty() && activeDeviceId == deviceId &&
			activeDeviceLastSeen.time_since_epoch().count() != 0 &&
			std::chrono::steady_clock::now() - activeDeviceLastSeen <= kConnectionTimeout;
	}

	bool TryClaimActiveDevice(std::string_view deviceId)
	{
		if (deviceId.empty())
			return false;
		const auto now = std::chrono::steady_clock::now();
		const auto unixNow = std::chrono::duration_cast<std::chrono::seconds>(
			std::chrono::system_clock::now().time_since_epoch()).count();
		bool newlyClaimed = false;
		{
			std::lock_guard lock(activeDeviceMutex);
			const bool expired = activeDeviceLastSeen.time_since_epoch().count() != 0 &&
				now - activeDeviceLastSeen > kConnectionTimeout;
			// Keep the slot reserved while the active controller is sending input.
			// A short gap between packets must not let another paired phone take over.
			if (activeDeviceId.empty() || activeDeviceId == deviceId || expired)
			{
				newlyClaimed = activeDeviceId != deviceId || expired;
				activeDeviceId = std::string(deviceId);
				activeDeviceLastSeen = now;
			}
			else
				return false;
		}

		// Persist the last successful connection once per session, not for every
		// input datagram. This timestamp is shown in the paired-device manager.
		if (newlyClaimed)
		{
			bool updated = false;
			{
				std::lock_guard lock(sessionMutex);
				for (auto& device : pairedDevices)
				{
					if (device.id == deviceId)
					{
						device.lastConnectedUnix = unixNow;
						updated = true;
						break;
					}
				}
			}
			if (updated)
				PersistPairedDevices();
		}
		return true;
	}

	bool IsConnected() const
	{
		std::lock_guard lock(activeDeviceMutex);
		if (activeDeviceId.empty() || activeDeviceLastSeen.time_since_epoch().count() == 0 ||
			std::chrono::steady_clock::now() - activeDeviceLastSeen > kConnectionTimeout)
			return false;
		std::lock_guard inputLock(inputMutex);
		return input.connected && std::chrono::steady_clock::now() - lastInput <= kConnectionTimeout;
	}

	bool Authenticate(std::string_view suppliedToken, const std::string& remoteIp) const
	{
		(void)remoteIp; // Tokens are device-specific and work across DHCP address changes.
		const auto deviceId = FindDeviceId(suppliedToken);
		return !deviceId.empty() && IsActiveDevice(deviceId);
	}


	void PersistPairedDevices()
	{
		auto configLock = GetConfigHandle().Lock();
		auto& persisted = GetConfig().remote_gamepad_devices;
		persisted.clear();
		{
			std::lock_guard lock(sessionMutex);
			persisted.reserve(pairedDevices.size());
			for (const auto& device : pairedDevices)
				persisted.push_back({ device.id, device.token, device.name, device.lastConnectedUnix });
		}
		GetConfigHandle().Save();
	}

	void AcceptLoop()
	{
		while (!stopping.load())
		{
			ReapFinishedClients();
			boost::system::error_code ec;
			auto socket = std::make_shared<Tcp::socket>(io);
			acceptor.accept(*socket, ec);
			if (stopping.load())
				break;
			if (ec)
			{
				if (ec == asio::error::operation_aborted || ec == asio::error::bad_descriptor)
					break;
				// The acceptor is non-blocking so Stop() is always observed.
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
				continue;
			}
			// On Windows an accepted socket inherits the listener's non-blocking
			// state. Client handlers use synchronous reads/writes, so force it back.
			socket->non_blocking(false, ec);
			socket->set_option(Tcp::no_delay(true), ec);
			{
				std::lock_guard lock(clientMutex);
				// Keep the listener bounded: one stream plus a small number of
				// short-lived pairing/camera requests is more than sufficient.
				if (activeSockets.size() >= 8)
				{
					boost::system::error_code ignored;
					socket->close(ignored);
					continue;
				}
				auto finished = std::make_shared<std::atomic<bool>>(false);
				activeSockets.push_back(socket);
				clientThreads.push_back({ std::thread([this, socket, finished]() {
					HandleClient(socket);
					finished->store(true);
				}), finished });
			}
		}
	}

	void RemoveClient(const std::shared_ptr<Tcp::socket>& socket)
	{
		std::lock_guard lock(clientMutex);
		std::erase(activeSockets, socket);
	}

	void HandlePair(const std::shared_ptr<Tcp::socket>& socket, const std::string& remoteIp, const std::string& path)
	{
		(void)remoteIp;
		const std::string suppliedPin = QueryValue(path, "pin");
		const std::string suppliedDeviceId = QueryValue(path, "device_id");
		std::string suppliedDeviceName = QueryValue(path, "name");
		const bool hasSuppliedDeviceName = !suppliedDeviceName.empty();
		if (!hasSuppliedDeviceName)
			suppliedDeviceName = "Android GamePad";
		if (suppliedDeviceName.size() > 96)
			suppliedDeviceName.resize(96);
		std::string response;
		int failureStatus = 0;
		std::string_view failureReason;
		std::string failureBody;
		bool addedDevice = false;
		bool changedDeviceName = false;
		{
			std::lock_guard lock(sessionMutex);
			if (suppliedPin != pin || pin.empty())
			{
				failureStatus = 403;
				failureReason = "Forbidden";
				failureBody = MakeApiError(ApiReturnCode::InvalidPin, "invalid_pin", "Pairing PIN is incorrect");
			}
			else if (suppliedDeviceId.empty() || suppliedDeviceId.size() > 128)
			{
				failureStatus = 400;
				failureReason = "Bad Request";
				failureBody = MakeApiError(ApiReturnCode::Unknown, "invalid_device", "Device identity is invalid");
			}
			else
			{
				auto existing = std::find_if(pairedDevices.begin(), pairedDevices.end(), [&](const auto& device) {
					return device.id == suppliedDeviceId;
				});
				if (existing == pairedDevices.end())
				{
					pairedDevices.push_back({ suppliedDeviceId, MakeRandomHex(16), suppliedDeviceName, 0 });
					existing = std::prev(pairedDevices.end());
					addedDevice = true;
				}
				else if (hasSuppliedDeviceName && existing->name != suppliedDeviceName)
				{
					existing->name = suppliedDeviceName;
					changedDeviceName = true;
				}
				response = fmt::format(
					"{{\"return_code\":{},\"status\":\"paired\",\"message\":\"GamePad paired successfully\",\"protocol\":\"cemu-remote-gamepad-v1\",\"server_id\":\"{}\",\"token\":\"{}\",\"udp_port\":{},\"video_path\":\"/stream\",\"camera_path\":\"/camera-rgb\",\"audio_packet_magic\":\"CMIC\",\"video_format\":\"H264\",\"video_codec\":\"avc1\"}}",
					ApiCode(ApiReturnCode::Paired), serverId, existing->token, udpPort);
			}
		}

		if (failureStatus == 0)
		{
			pairingGeneration.fetch_add(1, std::memory_order_relaxed);
			if (addedDevice || changedDeviceName)
				PersistPairedDevices();
			cemuLog_log(LogType::Force, "Remote GamePad: {} paired device '{}' ({}, http {}, udp {})",
				addedDevice ? "registered" : "recognized", suppliedDeviceName, suppliedDeviceId, httpPort, udpPort);
		}

		if (failureStatus != 0)
			WriteHttpResponse(*socket, failureStatus, failureReason, "application/json", failureBody);
		else
			WriteHttpResponse(*socket, 200, "OK", "application/json", response);
		RemoveClient(socket);
		return;
	}

	void HandleResume(const std::shared_ptr<Tcp::socket>& socket, const std::string& path)
	{
		const std::string suppliedDeviceId = QueryValue(path, "device_id");
		const std::string suppliedToken = QueryValue(path, "token");
		std::string suppliedDeviceName = QueryValue(path, "name");
		if (suppliedDeviceName.size() > 96)
			suppliedDeviceName.resize(96);
		std::string response;
		bool valid = false;
		bool changedDeviceName = false;
		{
			std::lock_guard lock(sessionMutex);
			for (auto& device : pairedDevices)
			{
				if (device.id == suppliedDeviceId && device.token == suppliedToken && !suppliedToken.empty())
				{
					valid = true;
					if (!suppliedDeviceName.empty() && device.name != suppliedDeviceName)
					{
						device.name = suppliedDeviceName;
						changedDeviceName = true;
					}
					response = fmt::format(
						"{{\"return_code\":{},\"status\":\"paired\",\"message\":\"GamePad pairing restored\",\"protocol\":\"cemu-remote-gamepad-v1\",\"server_id\":\"{}\",\"token\":\"{}\",\"udp_port\":{},\"video_path\":\"/stream\",\"camera_path\":\"/camera-rgb\",\"audio_packet_magic\":\"CMIC\",\"video_format\":\"H264\",\"video_codec\":\"avc1\"}}",
						ApiCode(ApiReturnCode::Paired), serverId, device.token, udpPort);
					break;
				}
			}
		}
		if (valid)
		{
			if (changedDeviceName)
				PersistPairedDevices();
			WriteHttpResponse(*socket, 200, "OK", "application/json", response);
		}
		else
			WriteHttpResponse(*socket, 403, "Forbidden", "application/json",
				MakeApiError(ApiReturnCode::NotPaired, "not_paired", "This device is not paired with Cemu"));
		RemoveClient(socket);
	}

	void HandleStream(const std::shared_ptr<Tcp::socket>& socket, const std::string& remoteIp, const std::string& path)
	{
		boost::system::error_code ec;

		const std::string suppliedToken = QueryValue(path, "token");
		const auto deviceId = FindDeviceId(suppliedToken);
		if (deviceId.empty() || !TryClaimActiveDevice(deviceId))
		{
			if (deviceId.empty())
				WriteHttpResponse(*socket, 403, "Forbidden", "application/json",
					MakeApiError(ApiReturnCode::NotPaired, "not_paired", "This device is not paired with Cemu"));
			else
				WriteHttpResponse(*socket, 409, "Conflict", "application/json",
					MakeApiError(ApiReturnCode::AlreadyConnected, "already_connected", "Another GamePad is already connected"));
			RemoveClient(socket);
			return;
		}

		// Several phones can be paired, but the stream/input slot is exclusive.
		// Reconnecting the same device replaces its stale TCP stream.
		const std::uint64_t myGeneration = streamGeneration.fetch_add(1) + 1;
		forceKeyFrame.store(true);
		{
			std::lock_guard lock(frameMutex);
			lastVideoCaptureRequest = {};
			pendingAudio.clear();
		}
		{
			boost::system::error_code optionEc;
			socket->set_option(Tcp::no_delay(true), optionEc);
			socket->set_option(asio::socket_base::send_buffer_size(1024 * 1024), optionEc);
		}
		streaming.store(true);
		cemuLog_log(LogType::Force,
			"Remote GamePad: video stream opened from {} (device {}, generation {})",
			remoteIp, deviceId, myGeneration);

		const std::string headers = fmt::format(
			"HTTP/1.1 200 OK\r\n"
			"Content-Type: multipart/x-mixed-replace; boundary=cemu-frame\r\n"
			"Cache-Control: no-store, no-cache, must-revalidate\r\n"
			"Pragma: no-cache\r\n"
			"X-Cemu-Return-Code: {}\r\n"
			"X-Cemu-Status: connected\r\n"
			"X-Cemu-Video-Mode: optional\r\n"
			"Connection: keep-alive\r\n"
			"\r\n",
			ApiCode(ApiReturnCode::Connected));
		asio::write(*socket, asio::buffer(headers), ec);

		std::uint64_t lastFrameSerial = 0;
		{
			std::lock_guard lock(frameMutex);
			lastFrameSerial = latestH264Serial;
		}
		bool waitingForFirstFrame = true;
		bool sentFirstFrame = false;
		while (!ec && !stopping.load() && streamGeneration.load() == myGeneration)
		{
			std::vector<std::uint8_t> accessUnit;
			std::vector<std::uint8_t> audioPcm;
			std::uint32_t audioSampleRate = 48000;
			std::uint8_t audioChannels = 2;
			std::uint64_t serial = 0;
			int width = 0;
			int height = 0;
			{
				std::unique_lock lock(frameMutex);
				frameCv.wait_for(lock, kStreamHeartbeatInterval, [this, lastFrameSerial, myGeneration]() {
					return stopping.load() || streamGeneration.load() != myGeneration ||
						latestH264Serial > lastFrameSerial || !pendingAudio.empty();
				});
				if (stopping.load() || streamGeneration.load() != myGeneration)
					break;
				const bool videoReady = latestH264Serial > lastFrameSerial;
				// Send video promptly when available, but drain queued audio before
				// it can build up. One DRC audio packet represents only 12 ms.
				const bool sendAudio = !pendingAudio.empty() && (!videoReady || pendingAudio.size() > 1);
				if (sendAudio)
				{
					auto packet = std::move(pendingAudio.front());
					pendingAudio.pop_front();
					audioPcm = std::move(packet.pcm);
					audioSampleRate = packet.sampleRate;
					audioChannels = packet.channels;
				}
				else if (videoReady)
				{
					accessUnit = latestH264;
					width = latestH264Width;
					height = latestH264Height;
					serial = latestH264Serial;
				}
			}

			if (!audioPcm.empty())
			{
				const std::string partHeader = fmt::format(
					"--cemu-frame\r\n"
					"Content-Type: audio/pcm\r\n"
					"Content-Length: {}\r\n"
					"X-Cemu-Audio-Sample-Rate: {}\r\n"
					"X-Cemu-Audio-Channels: {}\r\n"
					"X-Cemu-Audio-Format: s16le\r\n"
					"\r\n",
					audioPcm.size(), audioSampleRate, static_cast<unsigned int>(audioChannels));
				std::vector<std::uint8_t> wireAudio;
				wireAudio.reserve(partHeader.size() + audioPcm.size() + 2);
				wireAudio.insert(wireAudio.end(), partHeader.begin(), partHeader.end());
				wireAudio.insert(wireAudio.end(), audioPcm.begin(), audioPcm.end());
				wireAudio.push_back('\r');
				wireAudio.push_back('\n');
				asio::write(*socket, asio::buffer(wireAudio), ec);
				continue;
			}

			if (accessUnit.empty())
			{
				// A title may intentionally never render a DRC image. Keep the
				// transport alive and distinguish that valid idle state from a
				// broken TCP connection; input remains connected independently.
				if (waitingForFirstFrame)
				{
					waitingForFirstFrame = false;
					cemuLog_log(LogType::Force,
						"Remote GamePad: video stream is active but no DRC frame has been produced yet ({}); sending heartbeats",
						remoteIp);
				}
				asio::write(*socket, asio::buffer(kStreamHeartbeat.data(), kStreamHeartbeat.size()), ec);
				continue;
			}

			const std::string partHeader = fmt::format(
				"--cemu-frame\r\n"
				"Content-Type: video/h264\r\n"
				"Content-Length: {}\r\n"
				"X-Cemu-Frame: {}\r\n"
				"X-Cemu-Width: {}\r\n"
				"X-Cemu-Height: {}\r\n"
				"\r\n",
				accessUnit.size(), serial, width, height);
			std::vector<std::uint8_t> wireFrame;
			wireFrame.reserve(partHeader.size() + accessUnit.size() + 2);
			wireFrame.insert(wireFrame.end(), partHeader.begin(), partHeader.end());
			wireFrame.insert(wireFrame.end(), accessUnit.begin(), accessUnit.end());
			wireFrame.push_back('\r');
			wireFrame.push_back('\n');
			asio::write(*socket, asio::buffer(wireFrame), ec);
			lastFrameSerial = serial;
			if (!sentFirstFrame && !ec)
			{
				sentFirstFrame = true;
				cemuLog_log(LogType::Force,
					"Remote GamePad: first DRC video frame {} delivered to {} ({}x{})",
					serial, remoteIp, width, height);
			}
		}

		// Never clear the flag if a newer client already owns the stream. The
		// active device slot itself is released by the activity timeout, because
		// input may briefly continue even after a video stream is restarted.
		const bool superseded = streamGeneration.load() != myGeneration;
		if (!superseded)
		{
			streaming.store(false);
			std::lock_guard lock(frameMutex);
			pendingAudio.clear();
		}

		if (ec)
			cemuLog_log(LogType::Force, "Remote GamePad: video stream to {} closed: {}", remoteIp, ec.message());
		else if (superseded)
			cemuLog_log(LogType::Force, "Remote GamePad: video stream to {} replaced by a newer connection", remoteIp);
		else if (stopping.load())
			cemuLog_log(LogType::Force, "Remote GamePad: video stream to {} stopped with the server", remoteIp);

		boost::system::error_code ignored;
		socket->shutdown(Tcp::socket::shutdown_both, ignored);
		socket->close(ignored);
		RemoveClient(socket);
		return;
	}

	void HandleCamera(const std::shared_ptr<Tcp::socket>& socket, const std::string& remoteIp, const std::string& path, size_t contentLength, asio::streambuf& requestBuffer, std::istream& requestStream)
	{
		boost::system::error_code ec;

		constexpr size_t expectedRgbBytes = 640u * 480u * 3u;
		const std::string suppliedToken = QueryValue(path, "token");
		if (!Authenticate(suppliedToken, remoteIp) || contentLength != expectedRgbBytes)
		{
			WriteHttpResponse(*socket, 403, "Forbidden", "text/plain", "Not authorized or invalid camera frame size\n");
			RemoveClient(socket);
			return;
		}
		std::vector<std::uint8_t> body(contentLength);
		const size_t buffered = std::min(contentLength, requestBuffer.size());
		if (buffered != 0)
			requestStream.read(reinterpret_cast<char*>(body.data()), static_cast<std::streamsize>(buffered));
		if (buffered < contentLength)
			asio::read(*socket, asio::buffer(body.data() + buffered, contentLength - buffered),
			asio::transfer_exactly(contentLength - buffered), ec);
		if (ec)
		{
			WriteHttpResponse(*socket, 400, "Bad Request", "text/plain", "Invalid RGB frame\n");
			RemoveClient(socket);
			return;
		}
		{
			std::lock_guard lock(cameraMutex);
			cameraRgb = std::make_shared<const std::vector<std::uint8_t>>(std::move(body));
			cameraWidth = 640;
			cameraHeight = 480;
			++cameraGeneration;
			cameraUpdated = std::chrono::steady_clock::now();
		}
		WriteHttpResponse(*socket, 204, "No Content", "text/plain", "");
		RemoveClient(socket);
		return;
	}

	void HandleClient(const std::shared_ptr<Tcp::socket>& socket)
	{
		boost::system::error_code ec;
		const std::string remoteIp = socket->remote_endpoint(ec).address().to_string();
		if (ec)
		{
			RemoveClient(socket);
			return;
		}

		asio::streambuf requestBuffer(kMaxHttpHeaderBytes);
		asio::read_until(*socket, requestBuffer, "\r\n\r\n", ec);
		if (ec || requestBuffer.size() > kMaxHttpHeaderBytes)
		{
			RemoveClient(socket);
			return;
		}

		std::istream requestStream(&requestBuffer);
		std::string requestLine;
		std::getline(requestStream, requestLine);
		if (!requestLine.empty() && requestLine.back() == '\r')
			requestLine.pop_back();
		std::istringstream requestLineStream(requestLine);
		std::string method, path, version;
		requestLineStream >> method >> path >> version;
		if (method.empty() || path.empty())
		{
			WriteHttpResponse(*socket, 400, "Bad Request", "text/plain", "Bad request\n");
			RemoveClient(socket);
			return;
		}

		size_t contentLength = 0;
		std::string headerLine;
		while (std::getline(requestStream, headerLine) && headerLine != "\r")
		{
			if (!headerLine.empty() && headerLine.back() == '\r')
				headerLine.pop_back();
			const auto colon = headerLine.find(':');
			if (colon == std::string::npos)
				continue;
			std::string headerName = headerLine.substr(0, colon);
			std::transform(headerName.begin(), headerName.end(), headerName.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			if (headerName == "content-length")
			{
				const std::string value = headerLine.substr(colon + 1);
				try { contentLength = static_cast<size_t>(std::stoull(value)); }
				catch (...) { contentLength = 0; }
			}
		}

		if (method == "GET" && path.starts_with("/pair"))
		{
			HandlePair(socket, remoteIp, path);
			return;
		}

		if (method == "GET" && path.starts_with("/resume"))
		{
			HandleResume(socket, path);
			return;
		}

		if (method == "GET" && path.starts_with("/stream"))
		{
			HandleStream(socket, remoteIp, path);
			return;
		}

		if (method == "POST" && path.starts_with("/camera-rgb"))
		{
			HandleCamera(socket, remoteIp, path, contentLength, requestBuffer, requestStream);
			return;
		}

		WriteHttpResponse(*socket, 404, "Not Found", "text/plain", "Not found\n");
		RemoveClient(socket);
	}

	void SendRumble(bool enabled)
	{
		std::lock_guard lock(peerMutex);
		if (!hasPairedUdpEndpoint || rumbleActive == enabled)
			return;
		rumbleActive = enabled;
		const std::array<std::uint8_t, 5> packet{ 'C', 'R', 'M', 'B', static_cast<std::uint8_t>(enabled ? 1 : 0) };
		boost::system::error_code ec;
		udpSendSocket.send_to(asio::buffer(packet), pairedUdpEndpoint, 0, ec);
	}

	void ProcessInputJson(const char* data, size_t size, const Udp::endpoint& sender)
	{
		rapidjson::Document document;
		document.Parse(data, size);
		if (document.HasParseError() || !document.IsObject() ||
			!document.HasMember("token") || !document["token"].IsString())
		{
			// Um único float NaN/inf invalida o datagrama inteiro. Nunca descarte
			// isso em silêncio: loga (no máximo 1x/s) o motivo e o offset exato.
			static std::atomic<std::int64_t> s_lastErrMs{0};
			const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count();
			auto prev = s_lastErrMs.load();
			if (nowMs - prev > 1000 && s_lastErrMs.compare_exchange_strong(prev, nowMs))
			{
				if (document.HasParseError())
					cemuLog_log(LogType::Force,
						"Remote GamePad: CGP1 JSON invalido: {} (offset {}, {} bytes) de {}",
						rapidjson::GetParseError_En(document.GetParseError()),
						document.GetErrorOffset(), size, sender.address().to_string());
				else
					cemuLog_log(LogType::Force,
						"Remote GamePad: CGP1 sem token valido ({} bytes) de {}",
						size, sender.address().to_string());
			}
			return;
		}
		const std::string remoteIp = sender.address().to_string();
		const std::string_view suppliedToken(document["token"].GetString(), document["token"].GetStringLength());
		const std::string deviceId = FindDeviceId(suppliedToken);
		if (deviceId.empty() || !TryClaimActiveDevice(deviceId))
		{
			cemuLog_logDebugOnce(LogType::Force, "Remote GamePad: CGP1 from {} rejected (invalid token or another device is active)", remoteIp);
			return;
		}

		{
			std::lock_guard lock(peerMutex);
			const bool endpointChanged = !hasPairedUdpEndpoint || pairedUdpEndpoint != sender;
			pairedUdpEndpoint = sender;
			hasPairedUdpEndpoint = true;
			if (endpointChanged && rumbleActive)
			{
				const std::array<std::uint8_t, 5> rumblePacket{ 'C', 'R', 'M', 'B', 1 };
				boost::system::error_code sendError;
				udpSendSocket.send_to(asio::buffer(rumblePacket), pairedUdpEndpoint, 0, sendError);
			}
		}

		RemoteGamepadInputState next{};
		next.connected = true;
		if (document.HasMember("buttons") && document["buttons"].IsUint())
			next.buttons = document["buttons"].GetUint();
		if (document.HasMember("left") && document["left"].IsArray() && document["left"].Size() == 2 && document["left"][0].IsNumber() && document["left"][1].IsNumber())
		{
			next.leftX = static_cast<float>(std::clamp(document["left"][0].GetDouble(), -1.0, 1.0));
			next.leftY = static_cast<float>(std::clamp(document["left"][1].GetDouble(), -1.0, 1.0));
		}
		if (document.HasMember("right") && document["right"].IsArray() && document["right"].Size() == 2 && document["right"][0].IsNumber() && document["right"][1].IsNumber())
		{
			next.rightX = static_cast<float>(std::clamp(document["right"][0].GetDouble(), -1.0, 1.0));
			next.rightY = static_cast<float>(std::clamp(document["right"][1].GetDouble(), -1.0, 1.0));
		}
		if (document.HasMember("triggers") && document["triggers"].IsArray() && document["triggers"].Size() == 2 && document["triggers"][0].IsNumber() && document["triggers"][1].IsNumber())
		{
			next.leftTrigger = static_cast<float>(std::clamp(document["triggers"][0].GetDouble(), 0.0, 1.0));
			next.rightTrigger = static_cast<float>(std::clamp(document["triggers"][1].GetDouble(), 0.0, 1.0));
		}
		if (document.HasMember("touch") && document["touch"].IsObject())
		{
			const auto& touch = document["touch"];
			ReadBool(touch, "down", next.touchDown);
			float x = 0.0f, y = 0.0f;
			if (ReadNumber(touch, "x", x)) next.touchX = std::clamp(x, 0.0f, 1.0f);
			if (ReadNumber(touch, "y", y)) next.touchY = std::clamp(y, 0.0f, 1.0f);
		}
		ReadBool(document, "mic", next.micEnabled);
		ReadBool(document, "screen", next.screenButton);
		if (document.HasMember("battery") && document["battery"].IsUint())
			next.batteryLevel = static_cast<std::uint8_t>(std::min(document["battery"].GetUint(), 100u));
		if (document.HasMember("motion") && document["motion"].IsObject())
		{
			const auto& motion = document["motion"];
			next.motionValid = ReadFloatArray(motion, "accel", next.accel)
				&& ReadFloatArray(motion, "gyro", next.gyroChange);
			ReadFloatArray(motion, "orientation", next.gyroOrientation);
			ReadFloatArray(motion, "attitude", next.attitude);
			ReadFloatArray(motion, "magnet", next.magnetometer);
			ReadNumber(motion, "magnitude", next.accelerationMagnitude);
			ReadNumber(motion, "acceleration", next.accelerationFactor);
		}

		std::uint32_t sequence = 0;
		if (document.HasMember("seq") && document["seq"].IsUint())
			sequence = document["seq"].GetUint();
		{
			std::lock_guard lock(inputMutex);
			const auto now = std::chrono::steady_clock::now();
			// After a gap the client may have restarted (fresh process => seq 0).
			// Treat it as a new session instead of rejecting it as "old".
			const bool sessionRestarted = !input.connected || (now - lastInput) > kInputTimeout;
			if (haveSequence && !sessionRestarted && static_cast<std::int32_t>(sequence - lastSequence) <= 0)
			{
				cemuLog_logDebugOnce(LogType::Force, "Remote GamePad: dropped out-of-order CGP1 (seq {} after {})", sequence, lastSequence);
				return;
			}
			if (sessionRestarted)
				cemuLog_log(LogType::Force, "Remote GamePad: input stream (re)started from {} (seq {})", remoteIp, sequence);
			lastSequence = sequence;
			haveSequence = true;
			input = next;
			lastInput = now;
		}
		if (!next.micEnabled)
		{
			std::lock_guard lock(microphoneMutex);
			microphoneSamples.clear();
		}
	}

	void UdpLoop()
	{
		std::array<char, kMaxUdpPacketBytes> packet{};
		while (!stopping.load())
		{
			Udp::endpoint sender;
			boost::system::error_code ec;
			const size_t size = udpSocket.receive_from(asio::buffer(packet), sender, 0, ec);
			if (stopping.load())
				break;
			if (ec)
			{
				if (ec == asio::error::operation_aborted || ec == asio::error::bad_descriptor)
					break;
				if (ec == asio::error::would_block || ec == asio::error::try_again)
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				continue;
			}
			const std::string remoteIp = sender.address().to_string();
			if (size >= 5 && std::memcmp(packet.data(), "CGP1\n", 5) == 0)
			{
				ProcessInputJson(packet.data() + 5, size - 5, sender);
			}
			else if (size > 36 && std::memcmp(packet.data(), "CMIC", 4) == 0)
			{
				const std::string_view suppliedToken(packet.data() + 4, 32);
					if (!Authenticate(suppliedToken, remoteIp) || ((size - 36) % sizeof(std::int16_t)) != 0)
						continue;
				{
					std::lock_guard lock(inputMutex);
					if (!input.connected || !input.micEnabled || std::chrono::steady_clock::now() - lastInput > kInputTimeout)
						continue;
				}
				std::lock_guard lock(microphoneMutex);
				const auto* pcm = reinterpret_cast<const std::uint8_t*>(packet.data() + 36);
				const size_t sampleCount = (size - 36) / sizeof(std::int16_t);
				for (size_t i = 0; i < sampleCount; ++i)
				{
					const std::uint16_t raw = static_cast<std::uint16_t>(pcm[i * 2]) | (static_cast<std::uint16_t>(pcm[i * 2 + 1]) << 8);
					microphoneSamples.push_back(static_cast<std::int16_t>(raw));
				}
				while (microphoneSamples.size() > 32000)
					microphoneSamples.pop_front();
			}
		}
	}

	void EncoderLoop()
	{
		H264Encoder encoder;
		while (!stopping.load())
		{
			std::vector<std::uint8_t> pixels;
			int width = 0, height = 0;
			bool rgbaInput = false;
			std::uint64_t serial = 0;
			{
				std::unique_lock lock(frameMutex);
				frameCv.wait(lock, [this]() { return stopping.load() || pendingSerial > encodedSerial; });
				if (stopping.load())
					break;
				pixels.swap(pendingFrame);
				width = pendingWidth;
				height = pendingHeight;
				rgbaInput = pendingFrameIsRgba;
				serial = pendingSerial;
			}

			if (forceKeyFrame.exchange(false))
				encoder.ForceKeyFrame();

			std::vector<std::uint8_t> accessUnit;
			const bool encoded = encoder.Encode(pixels, width, height, rgbaInput, accessUnit);
			{
				std::lock_guard lock(frameMutex);
				if (encoded && !accessUnit.empty() && serial >= latestH264Serial)
				{
					latestH264 = std::move(accessUnit);
					latestH264Width = width;
					latestH264Height = height;
					latestH264Serial = serial;
				}
				encodedSerial = std::max(encodedSerial, serial);
			}
			frameCv.notify_all();

		}
	}
};

RemoteGamepadServer& RemoteGamepadServer::Get()
{
	static RemoteGamepadServer instance;
	return instance;
}

RemoteGamepadServer::~RemoteGamepadServer()
{
	Stop();
}

bool RemoteGamepadServer::Start(PairingInfo& info, std::string& error)
{
	std::unique_lock implLock(m_implMutex);
	if (m_impl && m_impl->running.load())
	{
		error = "Remote GamePad server is already running";
		return false;
	}
	m_impl = std::make_shared<Impl>();
	auto implPtr = m_impl;
	auto& impl = *implPtr;

	boost::system::error_code ec;
	impl.acceptor.open(Tcp::v4(), ec);
	if (ec)
	{
		error = fmt::format("TCP socket: {}", ec.message());
		m_impl.reset();
		return false;
	}
	impl.acceptor.set_option(Tcp::acceptor::reuse_address(true), ec);
	impl.acceptor.bind(Tcp::endpoint(Tcp::v4(), kDefaultHttpPort), ec);
	if (ec)
	{
		// A dynamic port allows a second Cemu instance or an existing service to
		// coexist. The actual port is returned in PairingInfo and the manual.
		impl.acceptor.bind(Tcp::endpoint(Tcp::v4(), 0), ec);
	}
	impl.acceptor.listen(asio::socket_base::max_listen_connections, ec);
	if (ec)
	{
		error = fmt::format("Unable to listen for remote GamePad clients: {}", ec.message());
		m_impl.reset();
		return false;
	}

	// Keep the accept loop non-blocking so Stop() can signal it to exit before
	// closing the acceptor from another thread.
	impl.acceptor.non_blocking(true, ec);
	if (ec)
	{
		error = fmt::format("Unable to configure remote GamePad listener: {}", ec.message());
		boost::system::error_code ignored;
		impl.acceptor.close(ignored);
		m_impl.reset();
		return false;
	}

	impl.udpSocket.open(Udp::v4(), ec);
	if (!ec)
	{
		impl.udpSocket.bind(Udp::endpoint(Udp::v4(), kDefaultUdpPort), ec);
		if (ec)
			impl.udpSocket.bind(Udp::endpoint(Udp::v4(), 0), ec);
	}
	if (ec)
	{
		error = fmt::format("Unable to open remote GamePad input socket: {}", ec.message());
		boost::system::error_code ignored;
		impl.acceptor.close(ignored);
		m_impl.reset();
		return false;
	}

	// As with the TCP acceptor, polling a non-blocking UDP socket lets the
	// receive thread observe the stop flag without racing a socket close.
	impl.udpSocket.non_blocking(true, ec);
	if (ec)
	{
		error = fmt::format("Unable to configure remote GamePad input socket: {}", ec.message());
		boost::system::error_code ignored;
		impl.acceptor.close(ignored);
		impl.udpSocket.close(ignored);
		m_impl.reset();
		return false;
	}

	impl.udpSendSocket.open(Udp::v4(), ec);
	if (!ec)
		impl.udpSendSocket.bind(Udp::endpoint(Udp::v4(), 0), ec);
	if (ec)
	{
		error = fmt::format("Unable to open remote GamePad feedback socket: {}", ec.message());
		boost::system::error_code ignored;
		impl.acceptor.close(ignored);
		impl.udpSocket.close(ignored);
		m_impl.reset();
		return false;
	}

	impl.httpPort = impl.acceptor.local_endpoint().port();
	impl.udpPort = impl.udpSocket.local_endpoint().port();
	impl.pin = MakePairingPin();
	{
		auto configLock = GetConfigHandle().Lock();
		impl.serverId = GetConfig().remote_gamepad_server_id.GetValue();
		const bool validServerId = impl.serverId.size() == 32 &&
			std::all_of(impl.serverId.begin(), impl.serverId.end(), [](unsigned char c) {
				return std::isxdigit(c) != 0;
			});
		if (!validServerId)
		{
			impl.serverId = MakeRandomHex(16);
			GetConfig().remote_gamepad_server_id = impl.serverId;
			if (!GetConfigHandle().Save())
			{
				// Do not leave a generated-but-unsaved value in memory: a later Start()
				// must retry persistence rather than reusing a transient identity.
				GetConfig().remote_gamepad_server_id = std::string{};
				error = "Unable to persist the Remote GamePad server identity in the Cemu configuration";
				boost::system::error_code ignored;
				impl.acceptor.close(ignored);
				impl.udpSocket.close(ignored);
				impl.udpSendSocket.close(ignored);
				m_impl.reset();
				return false;
			}
		}
		for (const auto& device : GetConfig().remote_gamepad_devices)
		{
			if (!device.device_id.empty() && device.token.size() == 32)
				impl.pairedDevices.push_back({ device.device_id, device.token, device.name, device.last_connected });
		}
	}
	impl.running.store(true);

	impl.acceptThread = std::thread([&impl]() { impl.AcceptLoop(); });
	impl.udpThread = std::thread([&impl]() { impl.UdpLoop(); });
	impl.encoderThread = std::thread([&impl]() { impl.EncoderLoop(); });

	info.pin = impl.pin;
	info.address = GetLanAddress(impl.io);
	info.httpPort = impl.httpPort;
	info.udpPort = impl.udpPort;
	return true;
}

void RemoteGamepadServer::Stop()
{
	std::unique_lock implLock(m_implMutex);
	if (!m_impl)
		return;
	auto implPtr = m_impl;
	auto& impl = *implPtr;

	impl.SendRumble(false);
	impl.stopping.store(true);
	impl.streamGeneration.fetch_add(1);
	impl.streaming.store(false);
	impl.frameCv.notify_all();

	// The acceptor and UDP socket are non-blocking. Let their worker threads
	// observe the stop flag and exit before closing those shared socket objects.
	if (impl.acceptThread.joinable()) impl.acceptThread.join();
	if (impl.udpThread.joinable()) impl.udpThread.join();
	if (impl.encoderThread.joinable()) impl.encoderThread.join();

	boost::system::error_code ignored;
	{
		std::lock_guard lock(impl.clientMutex);
		for (const auto& socket : impl.activeSockets)
		{
			socket->shutdown(Tcp::socket::shutdown_both, ignored);
			socket->close(ignored);
		}
	}
	impl.acceptor.close(ignored);
	impl.udpSocket.close(ignored);
	impl.udpSendSocket.close(ignored);

	for (auto& client : impl.clientThreads)
	{
		if (client.thread.joinable()) client.thread.join();
	}
	impl.clientThreads.clear();
	impl.activeSockets.clear();
	impl.running.store(false);
	m_impl.reset();
}

bool RemoteGamepadServer::IsRunning() const
{
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	return impl && impl->running.load();
}

bool RemoteGamepadServer::IsPaired() const
{
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	if (!impl)
		return false;
	std::lock_guard lock(impl->sessionMutex);
	return !impl->pairedDevices.empty();
}

bool RemoteGamepadServer::IsConnected() const
{
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	return impl && impl->IsConnected();
}

size_t RemoteGamepadServer::GetPairedDeviceCount() const
{
	return GetPairedDevices().size();
}

std::uint64_t RemoteGamepadServer::GetPairingGeneration() const
{
	std::shared_ptr<Impl> impl;
	{
		std::lock_guard lock(m_implMutex);
		impl = m_impl;
	}
	return impl ? impl->pairingGeneration.load(std::memory_order_relaxed) : 0;
}

std::vector<RemoteGamepadServer::PairedDeviceInfo> RemoteGamepadServer::GetPairedDevices() const
{
	std::vector<PairedDeviceInfo> devices;
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	if (impl)
	{
		std::lock_guard lock(impl->sessionMutex);
		devices.reserve(impl->pairedDevices.size());
		for (const auto& device : impl->pairedDevices)
			devices.push_back({ device.id, device.name, device.lastConnectedUnix });
		return devices;
	}

	auto configLock = GetConfigHandle().Lock();
	const auto& persisted = GetConfig().remote_gamepad_devices;
	devices.reserve(persisted.size());
	for (const auto& device : persisted)
		devices.push_back({ device.device_id, device.name, device.last_connected });
	return devices;
}

bool RemoteGamepadServer::RemovePairedDevice(const std::string& deviceId)
{
	if (deviceId.empty())
		return false;
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	if (impl)
	{
		bool removed = false;
		{
			std::lock_guard lock(impl->sessionMutex);
			auto it = std::find_if(impl->pairedDevices.begin(), impl->pairedDevices.end(),
				[&](const auto& device) { return device.id == deviceId; });
			if (it != impl->pairedDevices.end())
			{
				impl->pairedDevices.erase(it);
				removed = true;
			}
		}
		if (!removed)
			return false;
		bool wasActive = false;
		{
			std::lock_guard lock(impl->activeDeviceMutex);
			if (impl->activeDeviceId == deviceId)
			{
				impl->activeDeviceId.clear();
				impl->activeDeviceLastSeen = {};
				wasActive = true;
			}
		}
		if (wasActive)
		{
			impl->streamGeneration.fetch_add(1);
			impl->streaming.store(false);
			impl->SendRumble(false);
			std::lock_guard lock(impl->inputMutex);
			impl->input = {};
			impl->lastInput = {};
		}
		impl->PersistPairedDevices();
		return true;
	}

	{
		auto configLock = GetConfigHandle().Lock();
		auto& devices = GetConfig().remote_gamepad_devices;
		const auto oldSize = devices.size();
		std::erase_if(devices, [&](const auto& device) { return device.device_id == deviceId; });
		if (devices.size() == oldSize)
			return false;
	}
	GetConfigHandle().Save();
	return true;
}

void RemoteGamepadServer::ClearPairedDevices()
{
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	if (impl)
	{
		{
			std::lock_guard lock(impl->sessionMutex);
			impl->pairedDevices.clear();
		}
		{
			std::lock_guard lock(impl->activeDeviceMutex);
			impl->activeDeviceId.clear();
			impl->activeDeviceLastSeen = {};
		}
		impl->streamGeneration.fetch_add(1);
		impl->streaming.store(false);
		impl->SendRumble(false);
		{
			std::lock_guard lock(impl->inputMutex);
			impl->input = {};
			impl->lastInput = {};
		}
	}
	{
		auto configLock = GetConfigHandle().Lock();
		GetConfig().remote_gamepad_devices.clear();
	}
	GetConfigHandle().Save();
}

bool RemoteGamepadServer::GetPairingInfo(PairingInfo& info) const
{
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	if (!impl || !impl->running.load())
		return false;
	info.pin = impl->pin;
	info.address = GetLanAddress(impl->io);
	info.httpPort = impl->httpPort;
	info.udpPort = impl->udpPort;
	return true;
}


bool RemoteGamepadServer::WantsVideoFrame() const
{
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	return impl && impl->WantsVideoFrame();
}

bool RemoteGamepadServer::GetInputState(RemoteGamepadInputState& state) const
{
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	if (!impl)
		return false;
	std::lock_guard lock(impl->inputMutex);
	if (!impl->input.connected ||
		std::chrono::steady_clock::now() - impl->lastInput > kInputTimeout)
	{
		state = {};
		return false;
	}
	state = impl->input;
	return true;
}

void RemoteGamepadServer::SubmitVideoFrame(std::vector<std::uint8_t> rgb, int width, int height)
{
	if (width <= 0 || height <= 0 || width > 1920 || height > 1080 ||
		rgb.size() != static_cast<size_t>(width) * height * 3)
		return;
	std::shared_ptr<Impl> implPtr;
	{ std::lock_guard lock(m_implMutex); implPtr = m_impl; }
	if (!implPtr || !implPtr->running.load() || !implPtr->streaming.load())
		return;
	auto& impl = *implPtr;
	std::lock_guard lock(impl.frameMutex);
	impl.pendingFrame = std::move(rgb);
	impl.pendingWidth = width;
	impl.pendingHeight = height;
	impl.pendingFrameIsRgba = false;
	++impl.pendingSerial;
	impl.frameCv.notify_all();
}

void RemoteGamepadServer::SubmitVideoFrameRGBA(std::vector<std::uint8_t> rgba, int width, int height)
{
	if (width != kGamePadVideoWidth || height != kGamePadVideoHeight ||
		rgba.size() != static_cast<size_t>(width) * height * 4)
		return;
	std::shared_ptr<Impl> implPtr;
	{ std::lock_guard lock(m_implMutex); implPtr = m_impl; }
	if (!implPtr || !implPtr->running.load() || !implPtr->streaming.load())
		return;
	auto& impl = *implPtr;
	std::lock_guard lock(impl.frameMutex);
	impl.pendingFrame = std::move(rgba);
	impl.pendingWidth = width;
	impl.pendingHeight = height;
	impl.pendingFrameIsRgba = true;
	++impl.pendingSerial;
	impl.frameCv.notify_all();
}

bool RemoteGamepadServer::IsAudioRouteActive() const
{
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	return impl && impl->running.load() && impl->streaming.load() && impl->IsConnected();
}

bool RemoteGamepadServer::SubmitAudioSamples(const std::int16_t* samples, std::size_t sampleCount,
	std::uint32_t sampleRate, std::uint8_t channels)
{
	if (!samples || sampleCount == 0 || sampleRate != 48000 || channels != 2 ||
		sampleCount % channels != 0 || sampleCount > 4096)
		return false;

	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	if (!impl || !impl->running.load() || !impl->streaming.load() || !impl->IsConnected())
	{
		if (impl)
		{
			std::lock_guard lock(impl->frameMutex);
			impl->pendingAudio.clear();
		}
		return false;
	}

	Impl::AudioPacket packet;
	packet.sampleRate = sampleRate;
	packet.channels = channels;
	packet.pcm.resize(sampleCount * sizeof(std::int16_t));
	for (std::size_t i = 0; i < sampleCount; ++i)
	{
		const auto value = static_cast<std::uint16_t>(samples[i]);
		packet.pcm[i * 2] = static_cast<std::uint8_t>(value & 0xff);
		packet.pcm[i * 2 + 1] = static_cast<std::uint8_t>((value >> 8) & 0xff);
	}

	{
		std::lock_guard lock(impl->frameMutex);
		constexpr std::size_t kMaxQueuedAudioPackets = 8; // 96 ms at 48 kHz / 12 ms blocks
		while (impl->pendingAudio.size() >= kMaxQueuedAudioPackets)
			impl->pendingAudio.pop_front();
		impl->pendingAudio.emplace_back(std::move(packet));
	}
	impl->frameCv.notify_all();
	return true;
}

bool RemoteGamepadServer::GetCameraFrame(std::shared_ptr<const std::vector<std::uint8_t>>& rgb,
	int& width, int& height, std::uint64_t& generation) const
{
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	if (!impl)
		return false;
	std::lock_guard lock(impl->cameraMutex);
	if (!impl->cameraRgb || std::chrono::steady_clock::now() - impl->cameraUpdated > kCameraTimeout)
		return false;
	rgb = impl->cameraRgb; // ref-counted snapshot; no 921 KB copy on every CAMUpdate60
	width = impl->cameraWidth;
	height = impl->cameraHeight;
	generation = impl->cameraGeneration;
	return true;
}

bool RemoteGamepadServer::PopMicrophoneSamples(std::vector<std::int16_t>& samples, std::size_t maximumSamples)
{
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	if (!impl)
		return false;
	std::lock_guard lock(impl->microphoneMutex);
	if (impl->microphoneSamples.empty())
		return false;
	const size_t count = std::min(maximumSamples, impl->microphoneSamples.size());
	samples.clear();
	samples.reserve(count);
	for (size_t i = 0; i < count; ++i)
	{
		samples.push_back(impl->microphoneSamples.front());
		impl->microphoneSamples.pop_front();
	}
	return true;
}

void RemoteGamepadServer::SetRumble(bool enabled)
{
	std::shared_ptr<Impl> impl;
	{ std::lock_guard lock(m_implMutex); impl = m_impl; }
	if (impl && impl->running.load())
		impl->SendRumble(enabled);
}