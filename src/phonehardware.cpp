#include "phonehardware.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__linux__)
#include <dirent.h>
#include <charconv>
#include <csignal>
#include <chrono>
#include <sys/wait.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace PhoneHw
{
#if defined(__linux__)
	namespace
	{
		bool readText(const std::string& path, std::string& out)
		{
			const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
			if (fd < 0)
				return false;
			char buf[256];
			const ssize_t n = ::pread(fd, buf, sizeof(buf) - 1, 0);
			::close(fd);
			if (n < 0)
				return false;
			buf[n] = 0;
			out.assign(buf);
			while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' '))
				out.pop_back();
			return true;
		}

		bool readNumber(const std::string& path, double& out)
		{
			std::string text;
			if (!readText(path, text) || text.empty())
				return false;
			char* end = nullptr;
			const double v = std::strtod(text.c_str(), &end);
			if (end == text.c_str())
				return false;
			out = v;
			return true;
		}

		bool writeText(const std::string& path, const std::string& text)
		{
			const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
			if (fd < 0)
				return false;
			const ssize_t n = ::write(fd, text.data(), text.size());
			::close(fd);
			return n == (ssize_t)text.size();
		}

		std::vector<std::string> listDirectory(const std::string& path)
		{
			std::vector<std::string> names;
			if (DIR* dir = ::opendir(path.c_str()))
			{
				while (const dirent* entry = ::readdir(dir))
				{
					if (entry->d_name[0] != '.')
						names.emplace_back(entry->d_name);
				}
				::closedir(dir);
			}
			std::sort(names.begin(), names.end());
			return names;
		}

		bool fileExists(const std::string& path)
		{
			return ::access(path.c_str(), F_OK) == 0;
		}

		std::string lower(std::string s)
		{
			std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
			return s;
		}

		// "1, 0, 0; 0, 1, 0; 0, 0, 1"
		bool parseMountMatrix(const std::string& text, double out[9])
		{
			std::string clean = text;
			for (char& c : clean)
			{
				if (c == ',' || c == ';')
					c = ' ';
			}
			const char* p = clean.c_str();
			double values[9];
			for (double& v : values)
			{
				char* end = nullptr;
				v = std::strtod(p, &end);
				if (end == p)
					return false;
				p = end;
			}
			std::copy(values, values + 9, out);
			return true;
		}

		bool loadSource(const std::string& dir, const std::string& prefix, ImuSource& out)
		{
			// an accelerometer of the keyboard base of a laptop is not the one of the screen
			std::string location;
			if (readText(dir + "/" + prefix + "_location", location) || readText(dir + "/location", location))
			{
				if (lower(location).find("base") != std::string::npos)
					return false;
			}

			ImuSource source;
			source.directory = dir;
			readText(dir + "/name", source.name);
			static const char axes[3] = {'x', 'y', 'z'};
			double sharedScale = 0.0, sharedOffset = 0.0;
			const bool hasSharedScale = readNumber(dir + "/" + prefix + "_scale", sharedScale);
			const bool hasSharedOffset = readNumber(dir + "/" + prefix + "_offset", sharedOffset);
			for (int i = 0; i < 3; i++)
			{
				const std::string base = dir + "/" + prefix + "_" + axes[i];
				source.fd[i] = ::open((base + "_raw").c_str(), O_RDONLY | O_CLOEXEC);
				if (source.fd[i] < 0)
				{
					for (int fd : source.fd)
					{
						if (fd >= 0)
							::close(fd);
					}
					return false;
				}
				double scale = 0.0;
				if (!readNumber(base + "_scale", scale))
					scale = hasSharedScale ? sharedScale : 1.0;
				double offset = 0.0;
				if (!readNumber(base + "_offset", offset))
					offset = hasSharedOffset ? sharedOffset : 0.0;
				source.scale[i] = scale;
				source.offset[i] = offset;
			}
			std::string mount;
			if (readText(dir + "/" + prefix + "_mount_matrix", mount) || readText(dir + "/mount_matrix", mount))
				parseMountMatrix(mount, source.mount);
			out = source;
			return true;
		}

		void closeSource(ImuSource& s)
		{
			for (int& fd : s.fd)
			{
				if (fd >= 0)
					::close(fd);
				fd = -1;
			}
		}

		bool readSource(const ImuSource& s, double out[3])
		{
			double v[3];
			for (int i = 0; i < 3; i++)
			{
				char buf[64];
				const ssize_t n = ::pread(s.fd[i], buf, sizeof(buf) - 1, 0);
				if (n <= 0)
					return false;
				buf[n] = 0;
				v[i] = (std::strtod(buf, nullptr) + s.offset[i]) * s.scale[i];
			}
			for (int i = 0; i < 3; i++)
				out[i] = s.mount[i * 3 + 0] * v[0] + s.mount[i * 3 + 1] * v[1] + s.mount[i * 3 + 2] * v[2];
			return true;
		}

		constexpr int kBitsPerLong = sizeof(unsigned long) * 8;

		bool testBit(const unsigned long* bits, int bit)
		{
			return (bits[bit / kBitsPerLong] >> (bit % kBitsPerLong)) & 1UL;
		}
	} // namespace

	// ---------------------------------------------------------------- Imu

	Imu::~Imu()
	{
		close();
	}

	bool Imu::open(const std::string& root)
	{
		close();
		const std::string base = root;
		for (const std::string& entry : listDirectory(base))
		{
			if (entry.rfind("iio:device", 0) != 0)
				continue;
			const std::string dir = base + "/" + entry;
			if (!m_accel.valid())
				loadSource(dir, "in_accel", m_accel);
			if (!m_gyro.valid())
				loadSource(dir, "in_anglvel", m_gyro);
		}
		m_description.clear();
		if (m_accel.valid())
			m_description += "accelerometer: " + m_accel.directory + " (" + m_accel.name + ")";
		if (m_gyro.valid())
		{
			if (!m_description.empty())
				m_description += ", ";
			m_description += "gyroscope: " + m_gyro.directory + " (" + m_gyro.name + ")";
		}
		if (m_description.empty())
			m_description = "no accelerometer or gyroscope found in /sys/bus/iio/devices";
		if (!isOpen() && openSsc())
			m_description = "accelerometer and gyroscope through ssccli (libssc, SLPI)";
		return isOpen();
	}

	void Imu::close()
	{
		closeSource(m_accel);
		closeSource(m_gyro);
		closeSsc();
	}

	bool Imu::read(double acc[3], double gyro[3])
	{
		bool ok = true;
		acc[0] = acc[1] = acc[2] = 0.0;
		gyro[0] = gyro[1] = gyro[2] = 0.0;
		if (m_accel.valid())
			ok = readSource(m_accel, acc) && ok;
		if (m_gyro.valid())
			ok = readSource(m_gyro, gyro) && ok;
		if (m_sscAccel.sensor)
		{
			if (m_sscAccel.fd >= 0)
				drainSsc(m_sscAccel);
			restartSscIfNeeded(m_sscAccel);
			ok = m_sscAccel.received && ok;
			std::copy(m_sscAccel.value, m_sscAccel.value + 3, acc);
		}
		if (m_sscGyro.sensor)
		{
			if (m_sscGyro.fd >= 0)
				drainSsc(m_sscGyro);
			restartSscIfNeeded(m_sscGyro);
			ok = m_sscGyro.received && ok;
			std::copy(m_sscGyro.value, m_sscGyro.value + 3, gyro);
		}
		return ok;
	}

	// ssccli prints "Accelerometer sensor measurement: X=1.5 Y=-0.4 Z=9.7 m/s²" (m/s^2) and
	// "Gyroscope sensor measurement: X=.. Y=.. Z=.. rad/s", in the frame of the screen (x right, y top, z out of it).
	bool Imu::openSsc()
	{
		bool found = false;
		if (const char* path = std::getenv("PATH"))
		{
			std::string list = path;
			size_t start = 0;
			while (start <= list.size() && !found)
			{
				size_t end = list.find(':', start);
				if (end == std::string::npos)
					end = list.size();
				found = ::access((list.substr(start, end - start) + "/ssccli").c_str(), X_OK) == 0;
				start = end + 1;
			}
		}
		if (!found)
			return false;
		startSsc(m_sscAccel, "accelerometer");
		startSsc(m_sscGyro, "gyroscope");
		return m_sscAccel.fd >= 0 || m_sscGyro.fd >= 0;
	}

	void Imu::startSsc(SscChild& child, const char* sensor)
	{
		int fds[2];
		if (::pipe2(fds, O_CLOEXEC) < 0)
			return;
		const pid_t pid = ::fork();
		if (pid < 0)
		{
			::close(fds[0]);
			::close(fds[1]);
			return;
		}
		if (pid == 0)
		{
			// Clean signal state (the emulator may block or ignore some). No PR_SET_PDEATHSIG: it fires when the
			// forking *thread* ends, not the process. If we go away, ssccli ends on SIGPIPE at its next write.
			sigset_t all;
			sigemptyset(&all);
			::sigprocmask(SIG_SETMASK, &all, nullptr);
			::signal(SIGPIPE, SIG_DFL);
			::signal(SIGTERM, SIG_DFL);
			::signal(SIGCHLD, SIG_DFL);
			::dup2(fds[1], 1);
			const int devNull = ::open("/dev/null", O_WRONLY);
			if (devNull >= 0)
				::dup2(devNull, 2);
			// stdbuf: ssccli writes to a pipe, which would otherwise be fully buffered
			// ssccli stops by itself after --timeout seconds (10 by default): ask for a day, a restart covers the rest
			::execlp("stdbuf", "stdbuf", "-oL", "ssccli", "--timeout", "86400", "--sensor", sensor, (char*)nullptr);
			::execlp("ssccli", "ssccli", "--timeout", "86400", "--sensor", sensor, (char*)nullptr);
			::_exit(127);
		}
		::close(fds[1]);
		::fcntl(fds[0], F_SETFL, ::fcntl(fds[0], F_GETFL) | O_NONBLOCK);
		child.pid = pid;
		child.fd = fds[0];
		child.buffer.clear();
		child.received = false;
		child.sensor = sensor;
		child.startedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	void Imu::drainSsc(SscChild& child)
	{
		char buf[1024];
		for (;;)
		{
			const ssize_t n = ::read(child.fd, buf, sizeof(buf));
			if (n > 0)
			{
				child.buffer.append(buf, (size_t)n);
				continue;
			}
			if (n == 0) // ssccli ended (not installed, sensor refused...)
				reapSsc(child);
			break;
		}
		size_t eol;
		while ((eol = child.buffer.find('\n')) != std::string::npos)
		{
			const std::string line = child.buffer.substr(0, eol);
			child.buffer.erase(0, eol + 1);
			// "... X=0.01 Y=-0.02 Z=9.8 m/s": read without the locale of the process (sscanf would stop at the
			// decimal point on a system whose decimal separator is a comma, as in French)
			double v[3];
			int found = 0;
			for (const char* key : {"X=", "Y=", "Z="})
			{
				const size_t at = line.find(key);
				if (at == std::string::npos)
					break;
				size_t end = line.find(' ', at + 2);
				std::string number = line.substr(at + 2, end == std::string::npos ? std::string::npos : end - at - 2);
				std::replace(number.begin(), number.end(), ',', '.');
				const auto result = std::from_chars(number.data(), number.data() + number.size(), v[found]);
				if (result.ec != std::errc())
					break;
				found++;
			}
			if (found == 3)
			{
				child.value[0] = v[0];
				child.value[1] = v[1];
				child.value[2] = v[2];
				child.received = true;
			}
		}
		if (child.buffer.size() > 4096)
			child.buffer.clear();
	}

	void Imu::reapSsc(SscChild& child)
	{
		int status = 0;
		bool reaped = false;
		if (child.pid > 0)
		{
			::kill(child.pid, SIGTERM);
			pid_t r = ::waitpid(child.pid, &status, WNOHANG);
			if (r == 0)
			{
				// Ne pas bloquer le timer de mouvement : SIGKILL ne peut pas être
				// ignoré, puis on récupère immédiatement le processus.
				::kill(child.pid, SIGKILL);
				r = ::waitpid(child.pid, &status, 0);
			}
			reaped = (r == child.pid);
		}
		if (reaped)
		{
			std::fprintf(stderr, "Phone input: ssccli --sensor %s ended (%s %d)\n", child.sensor ? child.sensor : "?",
			             WIFSIGNALED(status) ? "signal" : "exit status",
			             WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
		}
		if (child.fd >= 0)
			::close(child.fd);
		child.pid = -1;
		child.fd = -1;
		child.received = false;
	}

	// a child that ended by itself is started again (at most a few times, and not faster than once a second)
	void Imu::restartSscIfNeeded(SscChild& child)
	{
		if (child.fd >= 0 || !child.sensor)
			return;
		const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
		// lived a while: it was a normal end (timeout), start again. Died at once: give up after 5 tries
		if (now - child.startedMs < 5000 && child.restarts >= 5)
			return;
		if (now - child.startedMs < 1000)
			return;
		const int restarts = (now - child.startedMs >= 5000) ? 0 : child.restarts + 1;
		const char* sensor = child.sensor;
		startSsc(child, sensor);
		child.restarts = restarts;
	}

	void Imu::closeSsc()
	{
		for (SscChild* child : {&m_sscAccel, &m_sscGyro})
		{
			if (child->pid > 0)
			{
				::kill(child->pid, SIGTERM);
				if (::waitpid(child->pid, nullptr, WNOHANG) == 0)
				{
					::kill(child->pid, SIGKILL);
					::waitpid(child->pid, nullptr, 0);
				}
			}
			if (child->fd >= 0)
				::close(child->fd);
			*child = SscChild{};
		}
	}

	// ---------------------------------------------------------------- Haptics

	Haptics::~Haptics()
	{
		close();
	}

	bool Haptics::openForceFeedback(const std::string& devicePath, std::string& detail)
	{
		const int fd = ::open(devicePath.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
		{
			detail = devicePath + ": " + std::strerror(errno);
			return false;
		}
		unsigned long ffBits[(FF_MAX + kBitsPerLong) / kBitsPerLong] = {};
		if (::ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ffBits)), ffBits) < 0)
		{
			::close(fd);
			detail = devicePath + ": no force feedback";
			return false;
		}
		if (testBit(ffBits, FF_RUMBLE))
			m_ffType = FfType::Rumble;
		else if (testBit(ffBits, FF_CONSTANT))
			m_ffType = FfType::Constant;
		else if (testBit(ffBits, FF_PERIODIC) && testBit(ffBits, FF_SINE))
			m_ffType = FfType::Periodic;
		else
		{
			::close(fd);
			detail = devicePath + ": no usable force feedback effect";
			return false;
		}
		if (testBit(ffBits, FF_GAIN))
		{
			input_event gain{};
			gain.type = EV_FF;
			gain.code = FF_GAIN;
			gain.value = 0xFFFF;
			if (::write(fd, &gain, sizeof(gain)) < 0)
			{
				// not fatal
			}
		}
		m_fd = fd;
		m_effectId = -1;
		m_activeMagnitude = -1;
		m_mode = Mode::ForceFeedback;
		return true;
	}

	bool Haptics::openLed(const std::string& directory)
	{
		if (!fileExists(directory))
			return false;
		if (::access((directory + "/duration").c_str(), W_OK) == 0 && ::access((directory + "/activate").c_str(), W_OK) == 0)
		{
			m_ledDir = directory;
			m_mode = Mode::LedTimed;
			return true;
		}
		if (::access((directory + "/brightness").c_str(), W_OK) == 0)
		{
			double max = 1.0;
			readNumber(directory + "/max_brightness", max);
			m_ledMax = std::max(1, (int)max);
			m_ledDir = directory;
			m_mode = Mode::LedBrightness;
			return true;
		}
		return false;
	}

	bool Haptics::open()
	{
		close();
		std::lock_guard lock(m_mutex);
		std::string problems;

		if (const char* forced = std::getenv("PHONE_HAPTICS_DEVICE"); forced && *forced)
		{
			const std::string path = forced;
			if (path.rfind("/dev/", 0) != 0) // a LED directory (/sys/class/leds/<name>), not a device node
			{
				if (openLed(path))
				{
					m_description = "vibration: LED " + m_ledDir;
					return true;
				}
				m_description = "vibration: PHONE_HAPTICS_DEVICE=" + path + " is not usable (not writable?)";
				return false;
			}
			std::string detail;
			if (openForceFeedback(path, detail))
			{
				m_description = "vibration: " + path + " (force feedback)";
				return true;
			}
			m_description = "vibration: " + detail;
			return false;
		}

		// 1. input devices with force feedback that are not gamepads (the virtual gamepad of
		//    wine-mobile-launcher has force feedback too)
		struct Candidate
		{
			std::string path;
			std::string name;
			int rank;
		};
		std::vector<Candidate> candidates;
		for (const std::string& entry : listDirectory("/dev/input"))
		{
			if (entry.rfind("event", 0) != 0)
				continue;
			const std::string path = "/dev/input/" + entry;
			const int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
			if (fd < 0)
			{
				if (errno == EACCES)
					problems += path + " (permission denied) ";
				continue;
			}
			unsigned long evBits[(EV_MAX + kBitsPerLong) / kBitsPerLong] = {};
			::ioctl(fd, EVIOCGBIT(0, sizeof(evBits)), evBits);
			if (testBit(evBits, EV_FF))
			{
				unsigned long keyBits[(KEY_MAX + kBitsPerLong) / kBitsPerLong] = {};
				::ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keyBits)), keyBits);
				bool gamepad = false;
				for (int key = BTN_JOYSTICK; key < BTN_DIGI; key++)
					gamepad = gamepad || testBit(keyBits, key);
				char nameBuf[128] = {};
				::ioctl(fd, EVIOCGNAME(sizeof(nameBuf) - 1), nameBuf);
				const std::string lname = lower(nameBuf);
				if (!gamepad)
				{
					const bool named = lname.find("haptic") != std::string::npos || lname.find("vib") != std::string::npos;
					candidates.push_back({path, nameBuf, named ? 0 : 1});
				}
			}
			::close(fd);
		}
		std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.rank < b.rank; });
		for (const Candidate& c : candidates)
		{
			std::string detail;
			if (openForceFeedback(c.path, detail))
			{
				m_description = "vibration: " + c.path + " \"" + c.name + "\" (force feedback)";
				return true;
			}
			problems += detail + " ";
		}

		// 2. vibrator LED (Android style timed output)
		for (const std::string& entry : listDirectory("/sys/class/leds"))
		{
			const std::string lname = lower(entry);
			if (lname.find("vibra") == std::string::npos && lname.find("haptic") == std::string::npos)
				continue;
			if (openLed("/sys/class/leds/" + entry))
			{
				m_description = "vibration: LED " + m_ledDir;
				return true;
			}
			problems += "/sys/class/leds/" + entry + " (not writable) ";
		}

		m_description = "no vibration motor found";
		if (!problems.empty())
			m_description += ": " + problems;
		return false;
	}

	void Haptics::close()
	{
		std::lock_guard lock(m_mutex);
		if (m_mode == Mode::None)
			return;
		// stop without taking the lock again
		if (m_mode == Mode::ForceFeedback && m_fd >= 0)
		{
			if (m_playing && m_effectId >= 0)
			{
				input_event ev{};
				ev.type = EV_FF;
				ev.code = (unsigned short)m_effectId;
				ev.value = 0;
				if (::write(m_fd, &ev, sizeof(ev)) < 0)
				{
					// ignore
				}
			}
			if (m_effectId >= 0)
				::ioctl(m_fd, EVIOCRMFF, m_effectId);
			::close(m_fd);
		}
		else if (m_mode == Mode::LedTimed)
			writeText(m_ledDir + "/activate", "0");
		else if (m_mode == Mode::LedBrightness)
			writeText(m_ledDir + "/brightness", "0");
		m_fd = -1;
		m_effectId = -1;
		m_playing = false;
		m_mode = Mode::None;
	}

	bool Haptics::uploadEffect(float strength)
	{
		const int magnitude = std::clamp((int)std::lround(strength * 65535.0f), 1, 65535);
		ff_effect effect{};
		effect.id = (short)m_effectId; // -1: the driver allocates one
		effect.direction = 0;
		effect.replay.length = 5000;
		effect.replay.delay = 0;
		switch (m_ffType)
		{
		case FfType::Rumble:
			effect.type = FF_RUMBLE;
			effect.u.rumble.strong_magnitude = (unsigned short)magnitude;
			effect.u.rumble.weak_magnitude = (unsigned short)magnitude;
			break;
		case FfType::Constant:
			effect.type = FF_CONSTANT;
			effect.u.constant.level = (short)(magnitude / 2);
			break;
		case FfType::Periodic:
			effect.type = FF_PERIODIC;
			effect.u.periodic.waveform = FF_SINE;
			effect.u.periodic.period = 8;
			effect.u.periodic.magnitude = (short)(magnitude / 2);
			break;
		}
		if (::ioctl(m_fd, EVIOCSFF, &effect) < 0)
			return false;
		m_effectId = effect.id;
		m_activeMagnitude = magnitude;
		return true;
	}

	void Haptics::sendPlay(int count)
	{
		input_event ev{};
		ev.type = EV_FF;
		ev.code = (unsigned short)m_effectId;
		ev.value = count;
		if (::write(m_fd, &ev, sizeof(ev)) < 0)
		{
			// the device may be gone, the next open() will tell
		}
	}

	void Haptics::start(float strength)
	{
		std::lock_guard lock(m_mutex);
		if (m_mode == Mode::None)
			return;
		strength = std::clamp(strength, 0.0f, 1.0f);
		if (strength <= 0.0f)
		{
			// same as stop(), without the lock
			if (m_playing)
			{
				if (m_mode == Mode::ForceFeedback)
					sendPlay(0);
				else if (m_mode == Mode::LedTimed)
					writeText(m_ledDir + "/activate", "0");
				else
					writeText(m_ledDir + "/brightness", "0");
				m_playing = false;
			}
			return;
		}
		const auto now = std::chrono::steady_clock::now();
		const bool expired = m_playing && now - m_lastPlay > std::chrono::milliseconds(4500);
		if (m_mode == Mode::ForceFeedback)
		{
			const int magnitude = std::clamp((int)std::lround(strength * 65535.0f), 1, 65535);
			bool changed = false;
			if (m_effectId < 0 || magnitude != m_activeMagnitude)
			{
				if (!uploadEffect(strength))
					return;
				changed = true;
			}
			if (!m_playing || expired || changed)
			{
				sendPlay(1);
				m_playing = true;
				m_lastPlay = now;
			}
		}
		else if (m_mode == Mode::LedTimed)
		{
			if (!m_playing || expired)
			{
				writeText(m_ledDir + "/duration", "5000");
				writeText(m_ledDir + "/activate", "1");
				m_playing = true;
				m_lastPlay = now;
			}
		}
		else // LedBrightness
		{
			if (!m_playing || std::fabs(strength - m_strength) > 0.01f)
			{
				writeText(m_ledDir + "/brightness", std::to_string(std::max(1, (int)std::lround(strength * m_ledMax))));
				m_playing = true;
			}
		}
		m_strength = strength;
	}

	void Haptics::stop()
	{
		start(0.0f);
	}

#else // not Linux

	Imu::~Imu() {}
	bool Imu::open(const std::string&)
	{
		m_description = "motion sensors: Linux only";
		return false;
	}
	void Imu::close() {}
	bool Imu::openSsc() { return false; }
	void Imu::closeSsc() {}
	void Imu::startSsc(SscChild&, const char*) {}
	void Imu::drainSsc(SscChild&) {}
	bool Imu::read(double acc[3], double gyro[3])
	{
		acc[0] = acc[1] = acc[2] = gyro[0] = gyro[1] = gyro[2] = 0.0;
		return false;
	}

	Haptics::~Haptics() {}
	bool Haptics::openForceFeedback(const std::string&, std::string&) { return false; }
	bool Haptics::openLed(const std::string&) { return false; }
	bool Haptics::open()
	{
		m_description = "vibration: Linux only";
		return false;
	}
	void Haptics::close() {}
	bool Haptics::uploadEffect(float) { return false; }
	void Haptics::sendPlay(int) {}
	void Haptics::start(float) {}
	void Haptics::stop() {}

#endif
} // namespace PhoneHw
