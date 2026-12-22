#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <set>
#include <deque>
#include <memory>
#include <algorithm>
#include <filesystem>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cerrno>
#include <climits>
#include <csignal>
#include <stdexcept>
#include <limits>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <termios.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <sys/random.h>
#include <linux/fs.h>

namespace fs = std::filesystem;

constexpr size_t MAX_CHUNK  = 128ULL * 1024 * 1024;
constexpr size_t MIN_CHUNK  = 4ULL * 1024 * 1024;
constexpr size_t FIRST_STEP = 8ULL * 1024 * 1024;

enum class Method { Zero = 0, One = 1, Random = 2 };

const char* methodName(Method m) {
    switch (m) {
        case Method::Zero:   return "Zero Fill";
        case Method::One:    return "One Fill";
        case Method::Random: return "Random Data Fill";
    }
    return "Zero Fill";
}

struct Device {
    std::string path, name, model, serial;
    std::string sysPath, type;
    uint64_t size = 0;
    int sector = 512;
    int partitions = 0;
    dev_t id = 0;
    std::vector<dev_t> children;
};

struct Mount {
    dev_t id;
    std::string point;
};

volatile std::sig_atomic_t g_sig = 0;

void onSignal(int) { g_sig = 1; }

/* ------------------------------------------------------------------ */
/*                              HELPERS                               */
/* ------------------------------------------------------------------ */

std::string readFile(const std::string& path) {
    std::ifstream f(path);
    std::string value;
    if (f) std::getline(f, value);
    return value;
}

std::string trim(std::string s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string humanSize(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB", "PB"};
    double value = static_cast<double>(bytes);
    int unit = 0;

    while (value >= 1000.0 && unit < 5) {
        value /= 1000.0;
        ++unit;
    }

    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.2f %s", value, units[unit]);
    return buf;
}

std::string fmtTime(long long s) {
    if (s < 0) return "--:--";
    char b[48];
    if (s >= 3600)
        std::snprintf(b, sizeof(b), "%lld:%02lld:%02lld",
                      s / 3600, (s % 3600) / 60, s % 60);
    else
        std::snprintf(b, sizeof(b), "%02lld:%02lld", s / 60, s % 60);
    return b;
}

bool readDevNumber(const std::string& path, dev_t& id) {
    const std::string value = readFile(path);
    unsigned int maj = 0, min = 0;

    if (std::sscanf(value.c_str(), "%u:%u", &maj, &min) != 2)
        return false;

    id = makedev(maj, min);
    return true;
}

/* ------------------------------------------------------------------ */
/*                       DEVICE DETECTION / INFO                      */
/* ------------------------------------------------------------------ */

std::string detectType(const Device& d) {
    const std::string& sp = d.sysPath;

    const bool isVirtual = sp.find("/virtual/") != std::string::npos;
    const bool isUsb     = sp.find("/usb") != std::string::npos;
    const bool isNvme    = d.name.rfind("nvme", 0) == 0 ||
                           sp.find("/nvme/") != std::string::npos;

    const std::string rot = trim(readFile(sp + "/queue/rotational"));
    const std::string rem = trim(readFile(sp + "/removable"));

    std::vector<std::string> tags;

    if (isVirtual) {
        tags.push_back("Virtual");
    } else {
        if (isUsb)  tags.push_back("USB");
        if (isNvme) tags.push_back("NVMe");
        if (rot == "1")      tags.push_back("HDD");
        else if (rot == "0") tags.push_back("SSD/Flash");
        if (rem == "1")      tags.push_back("Removable");
    }

    if (tags.empty()) return "Unknown";

    std::string out;
    for (size_t i = 0; i < tags.size(); ++i) {
        if (i) out += ", ";
        out += tags[i];
    }
    return out;
}

bool getDevice(const std::string& input, Device& d, std::string* err = nullptr) {
    auto bad = [&](const std::string& m) {
        if (err) *err = m;
        return false;
    };

    char resolved[PATH_MAX];

    if (!realpath(input.c_str(), resolved))
        return bad(std::strerror(errno));

    d = Device{};
    d.path = resolved;

    struct stat st {};

    if (stat(d.path.c_str(), &st) != 0)
        return bad(std::strerror(errno));

    if (!S_ISBLK(st.st_mode))
        return bad("not a block device");

    d.id = st.st_rdev;
    d.name = fs::path(d.path).filename().string();

    std::error_code ec;

    d.sysPath = fs::canonical(
        "/sys/dev/block/" + std::to_string(major(d.id)) + ":" +
        std::to_string(minor(d.id)), ec).string();

    if (ec || d.sysPath.empty())
        return bad("device not found in sysfs");

    if (fs::exists(d.sysPath + "/partition", ec))
        return bad("this is a partition, give the whole device");

    const int fd = open(d.path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);

    if (fd < 0)
        return bad(std::strerror(errno));

    unsigned long long bytes = 0;
    int sector = 0;

    const bool ok =
        ioctl(fd, BLKGETSIZE64, &bytes) == 0 &&
        ioctl(fd, BLKSSZGET, &sector) == 0;

    close(fd);

    if (!ok) return bad("cannot read device size (no media?)");

    d.size = static_cast<uint64_t>(bytes);
    d.sector = sector;

    if (d.size == 0)
        return bad("device size is 0");

    if (d.size > static_cast<uint64_t>(std::numeric_limits<off_t>::max()))
        return bad("device too large");

    if (sector < 512 || (sector & (sector - 1)) != 0 ||
        d.size % static_cast<uint64_t>(sector) != 0)
        return bad("unsupported sector geometry");

    d.model = trim(readFile(d.sysPath + "/device/model"));
    if (d.model.empty()) d.model = trim(readFile(d.sysPath + "/model"));
    d.serial = trim(readFile(d.sysPath + "/device/serial"));
    if (d.serial.empty()) d.serial = trim(readFile(d.sysPath + "/serial"));

    if (d.model.empty())  d.model = "Unknown";
    if (d.serial.empty()) d.serial = "Unknown";

    d.type = detectType(d);

    d.children.clear();
    d.partitions = 0;

    std::error_code ec2;

    for (const auto& entry : fs::directory_iterator(d.sysPath, ec2)) {
        std::error_code ec3;

        if (!fs::exists(entry.path() / "partition", ec3)) continue;

        dev_t child {};

        if (!readDevNumber(entry.path().string() + "/dev", child))
            return bad("cannot read partition numbers");

        d.children.push_back(child);
        ++d.partitions;
    }

    if (ec2) return bad("cannot scan device in sysfs");

    std::sort(d.children.begin(), d.children.end());
    return true;
}

bool sameDevice(const Device& a, const Device& b) {
    return a.id == b.id &&
           a.path == b.path &&
           a.sysPath == b.sysPath &&
           a.size == b.size &&
           a.serial == b.serial &&
           a.model == b.model &&
           a.sector == b.sector &&
           a.children == b.children;
}

/* ------------------------------------------------------------------ */
/*                          SAFETY CHECKS                             */
/* ------------------------------------------------------------------ */

bool backingContains(dev_t current, const Device& disk,
                     std::set<dev_t>& visited) {
    if (current == disk.id) return true;

    for (dev_t child : disk.children)
        if (current == child) return true;

    if (!visited.insert(current).second) return false;

    const std::string path =
        "/sys/dev/block/" + std::to_string(major(current)) + ":" +
        std::to_string(minor(current)) + "/slaves";

    std::error_code ec;

    if (!fs::exists(path, ec) || ec) return false;

    for (const auto& entry : fs::directory_iterator(path, ec)) {
        if (ec) return false;

        dev_t slave {};

        if (!readDevNumber(entry.path().string() + "/dev", slave))
            return false;

        if (backingContains(slave, disk, visited)) return true;
    }

    return false;
}

bool belongsToDisk(dev_t id, const Device& disk) {
    std::set<dev_t> visited;
    return backingContains(id, disk, visited);
}

std::string decodeMount(std::string s) {
    const std::pair<std::string, char> codes[] = {
        {"\\040", ' '},
        {"\\011", '\t'},
        {"\\012", '\n'},
        {"\\134", '\\'}
    };

    for (const auto& code : codes) {
        size_t pos = 0;

        while ((pos = s.find(code.first, pos)) != std::string::npos) {
            s.replace(pos, 4, 1, code.second);
            ++pos;
        }
    }

    return s;
}

std::vector<Mount> getMounts() {
    std::vector<Mount> result;
    std::ifstream file("/proc/self/mountinfo");

    if (!file)
        throw std::runtime_error("Cannot read /proc/self/mountinfo");

    std::string line;

    while (std::getline(file, line)) {
        std::istringstream ss(line);

        std::string id, parent, dev, root, point, options;

        if (!(ss >> id >> parent >> dev >> root >> point >> options))
            continue;

        unsigned int maj = 0, min = 0;

        if (std::sscanf(dev.c_str(), "%u:%u", &maj, &min) != 2)
            throw std::runtime_error("Invalid mountinfo entry");

        result.push_back({makedev(maj, min), decodeMount(point)});
    }

    return result;
}

std::vector<std::string> mountedPoints(const Device& d) {
    std::vector<std::string> points;

    for (const auto& m : getMounts())
        if (belongsToDisk(m.id, d)) points.push_back(m.point);

    return points;
}

bool hasHolders(const Device& d) {
    std::vector<dev_t> devices{d.id};

    for (dev_t child : d.children)
        devices.push_back(child);

    for (dev_t id : devices) {
        const std::string path =
            "/sys/dev/block/" + std::to_string(major(id)) + ":" +
            std::to_string(minor(id)) + "/holders";

        std::error_code ec;

        if (!fs::exists(path, ec) || ec) return true;

        fs::directory_iterator it(path, ec);

        if (ec) return true;
        if (it != fs::directory_iterator()) return true;
    }

    return false;
}

bool checkSwap(const Device& d) {
    std::ifstream file("/proc/swaps");

    if (!file) return true;

    std::string line;
    std::getline(file, line);

    while (std::getline(file, line)) {
        std::istringstream ss(line);
        std::string source;

        if (!(ss >> source)) return true;

        struct stat st {};

        if (stat(source.c_str(), &st) != 0) return true;

        const dev_t sourceDevice =
            S_ISBLK(st.st_mode) ? st.st_rdev : st.st_dev;

        if (belongsToDisk(sourceDevice, d)) return true;
    }

    return false;
}

std::string safetyStatus(const Device& d) {
    try {
        if (hasHolders(d))
            return "BLOCKED (ACTIVE RAID / LVM / HOLDER)";

        if (checkSwap(d))
            return "BLOCKED (ACTIVE SWAP / UNKNOWN SWAP)";

        const auto points = mountedPoints(d);

        if (!points.empty())
            return "BLOCKED (ACTIVE MOUNT: " + points.front() + ")";

        return "AVAILABLE";
    }
    catch (const std::exception&) {
        return "BLOCKED (SAFETY CHECK ERROR)";
    }
}

/* ------------------------------------------------------------------ */
/*                          TERMINAL / INPUT                          */
/* ------------------------------------------------------------------ */

struct Terminal {
    termios orig {};
    bool saved = false;

    void init() { saved = (tcgetattr(STDIN_FILENO, &orig) == 0); }

    void raw() {
        if (!saved) return;
        termios t = orig;
        t.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO);
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &t);
        std::cout << "\033[?25l" << std::flush;
    }

    void cooked() {
        if (saved) tcsetattr(STDIN_FILENO, TCSANOW, &orig);
        std::cout << "\033[?25h" << std::flush;
    }

    ~Terminal() {
        cooked();
        if (saved) tcflush(STDIN_FILENO, TCIFLUSH);
    }
};

enum class Key { Left, Right, Up, Down, Enter, Esc, Quit, Other };

bool inputReady(int ms) {
    pollfd p {STDIN_FILENO, POLLIN, 0};
    return poll(&p, 1, ms) > 0;
}

Key readKey() {
    for (;;) {
        if (g_sig) return Key::Quit;

        unsigned char c = 0;
        const ssize_t n = read(STDIN_FILENO, &c, 1);

        if (n < 0) {
            if (errno == EINTR) continue;
            return Key::Quit;
        }

        if (n == 0) return Key::Quit;

        if (c == '\n' || c == '\r') return Key::Enter;
        if (c == '\t') return Key::Right;
        if (c != 0x1B) return Key::Other;

        if (!inputReady(50)) return Key::Esc;

        unsigned char s = 0;

        if (read(STDIN_FILENO, &s, 1) != 1) return Key::Esc;
        if (s != '[' && s != 'O') return Key::Other;

        Key result = Key::Other;

        while (inputReady(50)) {
            unsigned char f = 0;

            if (read(STDIN_FILENO, &f, 1) != 1) break;

            if (f >= 0x40 && f <= 0x7E) {
                switch (f) {
                    case 'A': result = Key::Up;    break;
                    case 'B': result = Key::Down;  break;
                    case 'C': result = Key::Right; break;
                    case 'D': result = Key::Left;  break;
                    default: break;
                }
                break;
            }
        }

        return result;
    }
}

void termSize(int& rows, int& cols) {
    winsize ws {};

    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 &&
        ws.ws_row > 0 && ws.ws_col > 0) {
        rows = ws.ws_row;
        cols = ws.ws_col;
    } else {
        rows = 24;
        cols = 80;
    }
}

void clearScreen() {
    std::cout << "\033[2J\033[H" << std::flush;
}

std::string bannerStr() {
    return std::string("\033[1;36m") +
R"(██╗  ██╗██╗███╗   ███╗██████╗
╚██╗██╔╝██║████╗ ████║██╔══██╗
 ╚███╔╝ ██║██╔████╔██║██████╔╝
 ██╔██╗ ██║██║╚██╔╝██║██╔═══╝
██╔╝ ██╗██║██║ ╚═╝ ██║██║
╚═╝  ╚═╝╚═╝╚═╝     ╚═╝╚═╝)" + "\033[0m\n\n";
}

std::string field(const std::string& label, const std::string& value) {
    std::string l = label;
    while (l.size() < 16) l += ' ';
    return "  " + l + ": " + value + "\n";
}

std::string button(const char* text, bool focused) {
    const std::string t = std::string("[ ") + text + " ]";
    return focused ? "\033[7m" + t + "\033[0m" : t;
}

/* ------------------------------------------------------------------ */
/*                              SCREENS                               */
/* ------------------------------------------------------------------ */

void drawMain(const Device& d, Method m, int focus,
              const std::string& status, const std::string& note) {
    int rows, cols;
    termSize(rows, cols);

    std::ostringstream o;

    o << "\033[2J\033[H" << bannerStr();
    o << field("Device", d.path)
      << field("Device Model", d.model)
      << field("Device Size", humanSize(d.size))
      << field("Device Type", d.type)
      << field("Method", methodName(m))
      << "  " << (status == "AVAILABLE" ? "\033[1;32m" : "\033[1;31m")
      << "Status          : " << status << "\033[0m\n";

    if (!note.empty())
        o << "\n  \033[1;31m" << note << "\033[0m\n";

    const int width = 8 + 2 + 8 + 2 + 9;
    const int col = std::max(1, (cols - width) / 2 + 1);

    o << "\033[" << std::max(1, rows - 1) << ";" << col << "H"
      << button("Method", focus == 0) << "  "
      << button("Quit", focus == 1) << "  "
      << button("Write", focus == 2);

    o << "\033[" << rows << ";1H"
      << "\033[2m Left/Right: move   Enter: select\033[0m";

    std::cout << o.str() << std::flush;
}

void typeMenu(Method& method) {
    int sel = static_cast<int>(method);

    for (;;) {
        std::ostringstream o;

        o << "\033[2J\033[H" << bannerStr()
          << "  Select overwrite method:\n\n";

        for (int i = 0; i < 3; ++i) {
            o << "   " << (i == sel ? "\033[7m> " : "  ")
              << std::to_string(i + 1) << ". "
              << methodName(static_cast<Method>(i))
              << (i == sel ? "   \033[0m" : "") << "\n";
        }

        int rows, cols;
        termSize(rows, cols);

        o << "\033[" << rows << ";1H"
          << "\033[2m Up/Down: move   Enter: select   Esc: back\033[0m";

        std::cout << o.str() << std::flush;

        switch (readKey()) {
            case Key::Up:    sel = (sel + 2) % 3; break;
            case Key::Down:  sel = (sel + 1) % 3; break;
            case Key::Enter: method = static_cast<Method>(sel); return;
            case Key::Esc:
            case Key::Quit:  return;
            default: break;
        }
    }
}

// true tylko, gdy uzytkownik wpisal dokladnie y / Y i Enter
bool infoScreen(const Device& d, Method m, Terminal& term) {
    std::ostringstream o;

    o << "\033[2J\033[H" << bannerStr() << "\n\n"
      << field("Device", d.path)
      << field("Device Model", d.model)
      << field("Device Size", humanSize(d.size) + " (" +
                              std::to_string(d.size) + " bytes)")
      << field("Method", methodName(m))
      << field("Operation", "Full Device Overwrite")
      << "\n\033[1;31mThis operation is irreversible.\033[0m\n"
      << "Do you want to continue? [y/N] ";

    std::cout << o.str() << std::flush;

    term.cooked();
    tcflush(STDIN_FILENO, TCIFLUSH);

    std::string answer;

    if (!std::getline(std::cin, answer) || g_sig) return false;

    return trim(answer) == "y" || trim(answer) == "Y";
}

/* ------------------------------------------------------------------ */
/*                              WRITING                               */
/* ------------------------------------------------------------------ */

bool fillRandom(unsigned char* p, size_t n) {
    size_t got = 0;

    while (got < n) {
        const ssize_t r = getrandom(
            p + got, std::min<size_t>(n - got, 1u << 20), 0);

        if (r < 0) {
            if (errno == EINTR) {
                if (g_sig) return false;
                continue;
            }
            return false;
        }

        got += static_cast<size_t>(r);
    }

    return true;
}

void drawProgress(const Device& d, Method m, uint64_t done,
                  double speed, long long eta) {
    const int pct = static_cast<int>(done * 100 / d.size);
    const int W = 30;
    const int fill = pct * W / 100;

    const std::string bar =
        std::string(static_cast<size_t>(fill), '#') +
        std::string(static_cast<size_t>(W - fill), '-');

    std::ostringstream o;

    o << "\0338"
      << "Method: " << methodName(m) << "\033[K\n"
      << "Device: " << d.path << "\033[K\n"
      << "Progress: [" << bar << "] " << pct << "%\033[K\n"
      << "Written: " << humanSize(done) << " / " << humanSize(d.size)
      << "\033[K\n"
      << "Speed: "
      << (speed > 0 ? humanSize(static_cast<uint64_t>(speed)) + "/s"
                    : std::string("calculating..."))
      << "\033[K\n"
      << "ETA: " << fmtTime(eta) << "\033[K\n\n"
      << "\033[2mCtrl+C: abort\033[0m\033[K\n";

    std::cout << o.str() << std::flush;
}

size_t pickChunk(const Device& d) {
    const size_t align = std::max<size_t>(static_cast<size_t>(d.sector), 4096);

    size_t c = MAX_CHUNK;

    const long pages = sysconf(_SC_AVPHYS_PAGES);
    const long psize = sysconf(_SC_PAGESIZE);

    if (pages > 0 && psize > 0) {
        const uint64_t avail = static_cast<uint64_t>(pages) *
                               static_cast<uint64_t>(psize);
        c = static_cast<size_t>(
            std::min<uint64_t>(c, std::max<uint64_t>(MIN_CHUNK, avail / 8)));
    }

    if (c > d.size) c = static_cast<size_t>(d.size);

    c -= c % align;

    if (c == 0) c = static_cast<size_t>(d.sector);

    return c;
}

bool writeDevice(const Device& d, Method method, std::string& err) {
    bool direct = true;

    int fd = open(d.path.c_str(),
                  O_RDWR | O_EXCL | O_CLOEXEC | O_DIRECT);

    if (fd < 0 && errno == EINVAL) {
        direct = false; // urzadzenie nie wspiera O_DIRECT
        fd = open(d.path.c_str(), O_RDWR | O_EXCL | O_CLOEXEC);
    }

    if (fd < 0) {
        err = std::string("EXCLUSIVE OPEN FAILED: ") + std::strerror(errno);
        return false;
    }

    auto fail = [&](const std::string& message) {
        err = message;
        close(fd);
        return false;
    };

    struct stat st {};

    if (fstat(fd, &st) != 0 || !S_ISBLK(st.st_mode) || st.st_rdev != d.id)
        return fail("DEVICE IDENTITY CHECK FAILED");

    Device current;

    if (!getDevice(d.path, current) || !sameDevice(d, current))
        return fail("DEVICE IDENTITY CHANGED");

    const std::string status = safetyStatus(d);

    if (status != "AVAILABLE")
        return fail("DISK SAFETY CHECK FAILED: " + status);

    int readOnly = 0;

    if (ioctl(fd, BLKROGET, &readOnly) != 0 || readOnly)
        return fail("DISK IS READ-ONLY");

    const size_t align = std::max<size_t>(static_cast<size_t>(d.sector), 4096);
    const size_t chunk = pickChunk(d);

    void* raw = nullptr;

    if (posix_memalign(&raw, align, chunk) != 0)
        return fail("OUT OF MEMORY");

    std::unique_ptr<unsigned char, decltype(&std::free)> buffer(
        static_cast<unsigned char*>(raw), &std::free);

    std::memset(buffer.get(), method == Method::One ? 0xFF : 0x00, chunk);

    clearScreen();
    std::cout << bannerStr() << "\0337" << std::flush;

    using Clock = std::chrono::steady_clock;

    struct Sample { Clock::time_point t; uint64_t bytes; };

    std::deque<Sample> samples;
    const auto start = Clock::now();
    samples.push_back({start, 0});

    auto lastDraw = start;
    uint64_t offset = 0;

    size_t step = std::min<size_t>(FIRST_STEP, chunk);

    drawProgress(d, method, 0, 0.0, -1);

    while (offset < d.size) {
        if (g_sig)
            return fail("INTERRUPTED BY USER AT BYTE " +
                        std::to_string(offset));

        const size_t amount = static_cast<size_t>(
            std::min<uint64_t>(step, d.size - offset));

        if (amount % static_cast<size_t>(d.sector) != 0)
            return fail("SECTOR ALIGNMENT ERROR");

        if (method == Method::Random && !fillRandom(buffer.get(), amount))
            return fail("RANDOM DATA GENERATION FAILED");

        const auto stepStart = Clock::now();

        size_t done = 0;

        while (done < amount) {
            const ssize_t n = pwrite(
                fd,
                buffer.get() + done,
                amount - done,
                static_cast<off_t>(offset + done)
            );

            if (n < 0 && errno == EINTR) {
                if (g_sig)
                    return fail("INTERRUPTED BY USER AT BYTE " +
                                std::to_string(offset + done));
                continue;
            }

            if (n < 0)
                return fail(std::string("WRITE ERROR AT BYTE ") +
                            std::to_string(offset + done) + ": " +
                            std::strerror(errno));

            if (n == 0)
                return fail("SHORT WRITE AT BYTE " +
                            std::to_string(offset + done));

            done += static_cast<size_t>(n);
        }

        // Bez O_DIRECT dane musza dotrzec na urzadzenie, zanim je policzymy.
        if (!direct && fdatasync(fd) != 0)
            return fail(std::string("SYNC ERROR NEAR BYTE ") +
                        std::to_string(offset + amount) + ": " +
                        std::strerror(errno));

        offset += amount;

        const auto now = Clock::now();
        const auto took = now - stepStart;

        // Adaptacja kroku: duze bloki na szybkich urzadzeniach,
        // male na wolnych, zeby pasek postepu byl plynny.
        if (took < std::chrono::milliseconds(250) && step < chunk) {
            step = std::min(step * 2, chunk);
        } else if (took > std::chrono::seconds(1) && step > FIRST_STEP) {
            step = std::max(FIRST_STEP, step / 2);
            step -= step % align;
            if (step == 0) step = align;
        }

        if (offset == d.size ||
            now - lastDraw >= std::chrono::milliseconds(200)) {
            samples.push_back({now, offset});

            while (samples.size() > 2 &&
                   now - samples[1].t >= std::chrono::seconds(3))
                samples.pop_front();

            const double dt = std::chrono::duration<double>(
                now - samples.front().t).count();

            const double speed = dt > 0
                ? static_cast<double>(offset - samples.front().bytes) / dt
                : 0.0;

            const long long eta = speed > 0
                ? static_cast<long long>(
                      static_cast<double>(d.size - offset) / speed + 0.5)
                : -1;

            drawProgress(d, method, offset, speed, eta);
            lastDraw = now;
        }
    }

    if (fsync(fd) != 0)
        return fail("FSYNC FAILED");

    if (ioctl(fd, BLKFLSBUF) != 0)
        return fail("CACHE FLUSH FAILED");

    close(fd);
    return true;
}

/* ------------------------------------------------------------------ */
/*                                MAIN                                */
/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/*                                MAIN                                */
/* ------------------------------------------------------------------ */

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "ximp: bad usage\n"
                  << "Try 'ximp /dev/sdX'.\n";
        return 1;
    }

    if (geteuid() != 0) {
        std::cerr << "Run as root: sudo ./ximp " << argv[1] << "\n";
        return 1;
    }

    Device disk;
    std::string err;

    if (!getDevice(argv[1], disk, &err)) {
        std::cerr << "ximp: " << argv[1] << ": " << err << "\n";
        return 1;
    }

    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        std::cerr << "ximp: an interactive terminal is required\n";
        return 1;
    }

    struct sigaction sa {};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // bez SA_RESTART, zeby read() byl przerywany
    sigaction(SIGINT,  &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGHUP,  &sa, nullptr);

    Terminal term;
    term.init();

    try {
        Method method = Method::Zero; // domyslnie Zero Fill
        int focus = 0;
        std::string note;

        term.raw();

        for (;;) {
            const std::string status = safetyStatus(disk);

            drawMain(disk, method, focus, status, note);

            const Key k = readKey();

            if (k == Key::Quit) {
                clearScreen();
                return 0;
            }

            if (k == Key::Left)  { focus = (focus + 2) % 3; note.clear(); continue; }
            if (k == Key::Right) { focus = (focus + 1) % 3; note.clear(); continue; }
            if (k != Key::Enter) continue;

            note.clear();

            if (focus == 0) {
                typeMenu(method);
                continue;
            }

            if (focus == 1) {
                clearScreen();
                return 0;
            }

            // Write -> ekran Info (nic jeszcze nie jest zapisywane)
            if (status != "AVAILABLE") {
                note = "Cannot write: " + status;
                continue;
            }

            Device current;

            if (!getDevice(disk.path, current) || !sameDevice(disk, current)) {
                note = "DEVICE IDENTITY CHANGED";
                continue;
            }

            if (!infoScreen(disk, method, term)) {
                return 0;
            }

            break; // potwierdzone jawnie przez y / Y
        }

        term.raw();

        std::string werr;

        if (!writeDevice(disk, method, werr)) {
            std::cerr << "\nximp: " << werr
                      << " (device may be partially overwritten)\n";
            return 1;
        }

        std::cout << "\n";
        return 0;
    }
    catch (const std::exception& e) {
        std::cerr << "\nximp: " << e.what() << "\n";
        return 1;
    }
}
