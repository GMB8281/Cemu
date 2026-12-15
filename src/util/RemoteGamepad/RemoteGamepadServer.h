#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace RemoteGamepad
{
// Native DRC capture/encode resolution, shared by the renderers and the server.
inline constexpr int kVideoWidth = 854;
inline constexpr int kVideoHeight = 480;

	// Converts tightly packed RGB888 to I420. Older libyuv revisions used the
	// ARGB matrix for RAWToI420 even though RAW input is [R, G, B], so expand
	// RGB to RGBA and use ABGRToI420, which interprets little-endian
	// [R, G, B, A] memory correctly. Scratch storage is per-thread.
	bool ConvertRgb24ToI420(const std::uint8_t* rgb, int width, int height,
		std::uint8_t* y, int strideY, std::uint8_t* u, int strideU,
		std::uint8_t* v, int strideV);
}

// LAN-only remote Wii U GamePad transport. The public state is deliberately
// independent from wxWidgets and from the active graphics API.
struct RemoteGamepadInputState
{
	bool connected = false;
	std::uint32_t buttons = 0;
	float leftX = 0.0f;
	float leftY = 0.0f;
	float rightX = 0.0f;
	float rightY = 0.0f;
	float leftTrigger = 0.0f;
	float rightTrigger = 0.0f;
	bool touchDown = false;
	float touchX = 0.0f;
	float touchY = 0.0f;
	bool micEnabled = false;
	bool screenButton = false;
	std::uint8_t batteryLevel = 100;
	bool motionValid = false;
	std::array<float, 3> accel{0.0f, 0.0f, 1.0f};
	std::array<float, 3> gyroChange{};
	std::array<float, 3> gyroOrientation{};
	std::array<float, 9> attitude{1.0f, 0.0f, 0.0f,
								  0.0f, 1.0f, 0.0f,
								  0.0f, 0.0f, 1.0f};
	float accelerationMagnitude = 1.0f;
	float accelerationFactor = 1.0f;
	std::array<float, 3> magnetometer{};
};

class RemoteGamepadServer
{
public:
	struct PairingInfo
	{
		std::string pin;
		std::string address;
		std::uint16_t httpPort = 0;
		std::uint16_t udpPort = 0;
	};

	struct PairedDeviceInfo
	{
		std::string id;
		std::string name;
		std::int64_t lastConnectedUnix = 0;
	};

	static RemoteGamepadServer& Get();

	RemoteGamepadServer(const RemoteGamepadServer&) = delete;
	RemoteGamepadServer& operator=(const RemoteGamepadServer&) = delete;

	bool Start(PairingInfo& info, std::string& error);
	void Stop();
	bool IsRunning() const;
	bool IsPaired() const;
	bool IsConnected() const;
	size_t GetPairedDeviceCount() const;
	std::uint64_t GetPairingGeneration() const;
	std::vector<PairedDeviceInfo> GetPairedDevices() const;
	bool RemovePairedDevice(const std::string& deviceId);
	void ClearPairedDevices();
	bool GetPairingInfo(PairingInfo& info) const;

	// True only when a video client is connected AND the 60 fps capture interval
	// has elapsed. Renderers must use this instead of IsStreaming() so the
	// expensive GPU readback is skipped for frames that would be dropped anyway.
	bool WantsVideoFrame() const;

	bool GetInputState(RemoteGamepadInputState& state) const;
	void SubmitVideoFrame(std::vector<std::uint8_t> rgb, int width, int height);
	void SubmitVideoFrameRGBA(std::vector<std::uint8_t> rgba, int width, int height);
	// Queue interleaved signed 16-bit PCM for the active GamePad stream.
	// Returns false when no remote GamePad/stream is ready so the caller can
	// continue playing through Cemu's configured local GamePad audio device.
	bool SubmitAudioSamples(const std::int16_t* samples, std::size_t sampleCount,
		std::uint32_t sampleRate, std::uint8_t channels);
	bool IsAudioRouteActive() const;
	bool GetCameraFrame(std::shared_ptr<const std::vector<std::uint8_t>>& rgb,
		int& width, int& height, std::uint64_t& generation) const;
	bool PopMicrophoneSamples(std::vector<std::int16_t>& samples, std::size_t maximumSamples);
	void SetRumble(bool enabled);

private:
	RemoteGamepadServer() = default;
	~RemoteGamepadServer();

	// The socket implementation is hidden in the .cpp to keep Boost.Asio out of
	// all emulator headers and precompiled headers.
	struct Impl;
	mutable std::mutex m_implMutex;
	std::shared_ptr<Impl> m_impl;
};