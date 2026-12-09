#pragma once

// Access to the sensors and the vibration motor of a Linux phone, without any dependency on Cemu.
//
//  - Imu: accelerometer and gyroscope through the Industrial I/O subsystem (sysfs, /sys/bus/iio/devices), or, when
//    the kernel exposes none (Qualcomm phones whose sensors sit behind the SLPI), through libssc's `ssccli`
//    (`ssccli --sensor accelerometer|gyroscope`, started as child processes).
//  - Haptics: the vibration motor, either an input device with force feedback (FF_RUMBLE, FF_CONSTANT or
//    FF_PERIODIC, e.g. pm8xxx-vib, qcom-hv-haptics) or a "vibrator" LED of the leds class (activate + duration).
//
// Everything is a no-op on platforms other than Linux (open() fails and says why).
// The same file is used by Cemu-arm64 (src/input/api/Phone).

#include <array>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>

namespace PhoneHw
{
	// One IIO channel group (three axes of the accelerometer or of the gyroscope)
	struct ImuSource
	{
		std::string directory; // /sys/bus/iio/devices/iio:deviceN
		std::string name;
		int fd[3] = {-1, -1, -1};
		double scale[3] = {0.0, 0.0, 0.0};  // multiplier of (raw + offset): m/s^2 or rad/s
		double offset[3] = {0.0, 0.0, 0.0};
		double mount[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}; // row-major, sensor frame -> screen frame
		bool valid() const { return fd[0] >= 0 && fd[1] >= 0 && fd[2] >= 0; }
	};

	// `ssccli --sensor <name>` child process and its latest measurement
	struct SscChild
	{
		int pid = -1;
		int fd = -1;
		std::string buffer;
		double value[3] = {0.0, 0.0, 0.0};
		bool received = false;
		const char* sensor = nullptr; // "accelerometer" / "gyroscope"
		int restarts = 0;
		long long startedMs = 0;
	};

	class Imu
	{
	public:
		Imu() = default;
		~Imu();
		Imu(const Imu&) = delete;
		Imu& operator=(const Imu&) = delete;

		// Looks for an accelerometer and a gyroscope. Returns true when at least one of them was found.
		// The sensors are expected in the frame of the screen: x to the right, y to the top, z out of the screen
		// (what the mount_matrix of the IIO device converts to).
		// root: where the IIO devices are (only changed by tests)
		bool open(const std::string& root = "/sys/bus/iio/devices");
		void close();

		bool hasAccelerometer() const { return m_accel.valid() || m_sscAccel.fd >= 0; }
		bool hasGyroscope() const { return m_gyro.valid() || m_sscGyro.fd >= 0; }
		bool isOpen() const { return hasAccelerometer() || hasGyroscope(); }

		// m/s^2 and rad/s. A sensor that is missing gives zeros. Returns false when a read failed.
		bool read(double acc[3], double gyro[3]);

		// human readable summary of what was found (for logs and for the settings page)
		const std::string& description() const { return m_description; }

	private:
		bool openSsc();
		void closeSsc();
		static void startSsc(SscChild& child, const char* sensor);
		static void drainSsc(SscChild& child);
		static void reapSsc(SscChild& child); // ssccli ended by itself: collect it and say why
		static void restartSscIfNeeded(SscChild& child);

		ImuSource m_accel;
		ImuSource m_gyro;
		SscChild m_sscAccel;
		SscChild m_sscGyro;
		std::string m_description;
	};

	class Haptics
	{
	public:
		Haptics() = default;
		~Haptics();
		Haptics(const Haptics&) = delete;
		Haptics& operator=(const Haptics&) = delete;

		// PHONE_HAPTICS_DEVICE=/dev/input/eventN (or /sys/class/leds/<name>) forces the device
		bool open();
		void close();
		bool isOpen() const { return m_mode != Mode::None; }

		// strength 0..1. Keeps vibrating until stop() (or about 5 s for force feedback devices: it is renewed).
		// Cheap to call every frame.
		void start(float strength);
		void stop();

		const std::string& description() const { return m_description; }

	private:
		enum class Mode
		{
			None,
			ForceFeedback,
			LedTimed,      // /sys/class/leds/<n>/{duration,activate}
			LedBrightness, // /sys/class/leds/<n>/brightness
		};
		enum class FfType
		{
			Rumble,
			Constant,
			Periodic
		};

		bool openForceFeedback(const std::string& devicePath, std::string& detail);
		bool openLed(const std::string& directory);
		bool uploadEffect(float strength);
		void sendPlay(int count);

		Mode m_mode = Mode::None;
		FfType m_ffType = FfType::Rumble;
		int m_fd = -1;           // event device
		int m_effectId = -1;
		int m_activeMagnitude = 0; // magnitude of the uploaded effect (0..0xFFFF)
		std::string m_ledDir;
		int m_ledMax = 1;
		bool m_playing = false;
		float m_strength = 0.0f;
		std::chrono::steady_clock::time_point m_lastPlay{};
		std::mutex m_mutex;
		std::string m_description;
	};
} // namespace PhoneHw
