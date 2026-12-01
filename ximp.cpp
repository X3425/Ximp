
#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <set>
#include <algorithm>
#include <filesystem>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cerrno>
#include <climits>
#include <stdexcept>
#include <limits>

#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <linux/fs.h>

namespace fs = std::filesystem;

constexpr size_t CHUNK = 4 * 1024 * 1024;

struct Device {
    std::string path, name, model, serial;
    std::string sysPath, transport;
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

void clearScreen() {
    std::cout << "\033[2J\033[H" << std::flush;
}

void banner() {
    std::cout << "\033[1;36m";
    std::cout <<
R"(██╗  ██╗██╗███╗   ███╗██████╗
╚██╗██╔╝██║████╗ ████║██╔══██╗
 ╚███╔╝ ██║██╔████╔██║██████╔╝
 ██╔██╗ ██║██║╚██╔╝██║██╔═══╝
██╔╝ ██╗██║██║ ╚═╝ ██║██║
╚═╝  ╚═╝╚═╝╚═╝     ╚═╝╚═╝)";
    std::cout << "\033[0m\n\n";
}

std::string humanSize(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    int unit = 0;

    while (value >= 1000.0 && unit < 4) {
        value /= 1000.0;
        ++unit;
    }

    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.2f %s", value, units[unit]);
    return buf;
}

bool readDevNumber(const std::string& path, dev_t& id) {
    const std::string value = readFile(path);
    unsigned int maj = 0, min = 0;

    if (std::sscanf(value.c_str(), "%u:%u", &maj, &min) != 2)
        return false;

    id = makedev(maj, min);
    return true;
}

bool hasAtaTransport(const std::string& path) {
    size_t pos = 0;

    while ((pos = path.find("/ata", pos)) != std::string::npos) {
        const size_t next = pos + 4;

        if (next < path.size() &&
            path[next] >= '0' && path[next] <= '9' &&
            path.find('/', next) != std::string::npos)
            return true;

        pos += 4;
    }

    return false;
}

bool hasSasTransport(const std::string& path) {
    return path.find("/end_device-") != std::string::npos &&
           path.find("/port-") != std::string::npos;
}

bool isSupportedHDD(const std::string& name, std::string& transport) {
    const std::string sys = "/sys/block/" + name;

    if (!fs::exists(sys + "/device")) return false;
    if (fs::exists("/sys/class/block/" + name + "/partition")) return false;
    if (trim(readFile(sys + "/queue/rotational")) != "1") return false;
    if (trim(readFile(sys + "/removable")) != "0") return false;

    std::error_code ec;
    const fs::path resolved = fs::canonical(sys + "/device", ec);
    if (ec) return false;

    const std::string devicePath = resolved.string();

    if (devicePath.find("/usb") != std::string::npos) return false;
    if (devicePath.find("/virtual/") != std::string::npos) return false;

    if (hasAtaTransport(devicePath)) {
        transport = "SATA / ATA HDD";
        return true;
    }

    if (hasSasTransport(devicePath)) {
        transport = "SAS HDD";
        return true;
    }

    return false;
}

bool getDevice(const std::string& input, Device& d) {
    char resolved[PATH_MAX];

    if (!realpath(input.c_str(), resolved)) return false;

    d.path = resolved;

    struct stat st {};
    if (stat(d.path.c_str(), &st) != 0 || !S_ISBLK(st.st_mode))
        return false;

    d.id = st.st_rdev;
    d.name = fs::path(d.path).filename().string();

    if (!isSupportedHDD(d.name, d.transport)) return false;

    const std::string sys = "/sys/block/" + d.name;

    std::error_code ec;
    d.sysPath = fs::canonical(sys, ec).string();

    if (ec || d.sysPath.empty()) return false;

    const int fd = open(d.path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;

    unsigned long long bytes = 0;
    int sector = 0;

    const bool ok =
        ioctl(fd, BLKGETSIZE64, &bytes) == 0 &&
        ioctl(fd, BLKSSZGET, &sector) == 0;

    close(fd);

    if (!ok) return false;

    d.size = static_cast<uint64_t>(bytes);
    d.sector = sector;

    if (d.size == 0 ||
        d.size > static_cast<uint64_t>(std::numeric_limits<off_t>::max()))
        return false;

    if (sector < 512 || (sector & (sector - 1)) != 0 ||
        d.size % static_cast<uint64_t>(sector) != 0)
        return false;

    d.model = trim(readFile(sys + "/device/model"));
    d.serial = trim(readFile(sys + "/device/serial"));

    if (d.model.empty()) d.model = "Unknown";
    if (d.serial.empty()) d.serial = "Unknown";

    d.children.clear();
    d.partitions = 0;

    for (const auto& entry : fs::directory_iterator(sys, ec)) {
        if (ec) return false;
        if (!fs::exists(entry.path() / "partition")) continue;

        dev_t child {};

        if (!readDevNumber(entry.path().string() + "/dev", child))
            return false;

        d.children.push_back(child);
        ++d.partitions;
    }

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
           a.transport == b.transport &&
           a.children == b.children;
}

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

bool checkAllMounts(const Device& d) {
    const auto mounts = getMounts();

    for (const auto& m : mounts)
        if (belongsToDisk(m.id, d)) return true;

    return false;
}

void showMounts(const Device& d) {
    const auto mounts = getMounts();

    for (const auto& m : mounts)
        if (belongsToDisk(m.id, d))
            std::cout << "    Mounted at: " << m.point << "\n";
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

        if (checkAllMounts(d))
            return "BLOCKED (ACTIVE MOUNT)";

        return "AVAILABLE";
    }
    catch (const std::exception&) {
        return "BLOCKED (SAFETY CHECK ERROR)";
    }
}

bool prepareDisk(const Device& d) {
    std::cout << "\nChecking disk safety...\n";

    if (hasHolders(d)) {
        std::cerr << "ERROR: ACTIVE RAID / LVM / HOLDER\n";
        return false;
    }

    if (checkSwap(d)) {
        std::cerr << "ERROR: SWAP OR UNKNOWN SWAP STATE\n";
        return false;
    }

    if (checkAllMounts(d)) {
        std::cerr << "ERROR: DISK HAS ACTIVE MOUNTS\n";
        showMounts(d);
        return false;
    }

    std::cout << "Mount check: OK\n";
    std::cout << "Swap check: OK\n";
    std::cout << "Holder check: OK\n";

    return true;
}

std::vector<Device> scanDevices() {
    std::vector<Device> devices;
    std::error_code ec;

    for (const auto& entry : fs::directory_iterator("/sys/block", ec)) {
        if (ec)
            throw std::runtime_error("Cannot scan /sys/block");

        const std::string name = entry.path().filename().string();

        Device d;

        if (getDevice("/dev/" + name, d))
            devices.push_back(std::move(d));
    }

    std::sort(devices.begin(), devices.end(),
              [](const Device& a, const Device& b) {
                  return a.path < b.path;
              });

    return devices;
}

void showDeviceList(const std::vector<Device>& devices) {
    clearScreen();
    banner();

    std::cout << "AVAILABLE SATA / SAS HDDs\n\n";

    if (devices.empty()) {
        std::cout << "No supported SATA / SAS rotational HDDs found.\n";
        return;
    }

    for (size_t i = 0; i < devices.size(); ++i) {
        const Device& d = devices[i];
        const std::string status = safetyStatus(d);

        std::cout << "[" << (i + 1) << "] " << d.path << "\n"
                  << "    MODEL: " << d.model << "\n"
                  << "    SIZE:  " << humanSize(d.size) << "\n"
                  << "    PARTITIONS: " << d.partitions << "\n"
                  << "    STATUS: " << status << "\n\n";
    }

    std::cout << "----------------------------------------\n";
    std::cout << "Select disk [0/" << devices.size()
              << "]: " << std::flush;
}

bool writeZerosAndVerify(const Device& d) {
    const int fd = open(d.path.c_str(), O_RDWR | O_EXCL | O_CLOEXEC);

    if (fd < 0) {
        std::cerr << "EXCLUSIVE OPEN FAILED: "
                  << std::strerror(errno) << "\n";
        return false;
    }

    auto fail = [&](const std::string& message) {
        std::cerr << "\n" << message << "\n";
        close(fd);
        return false;
    };

    struct stat st {};

    if (fstat(fd, &st) != 0 ||
        !S_ISBLK(st.st_mode) ||
        st.st_rdev != d.id)
        return fail("DEVICE IDENTITY CHECK FAILED");

    Device current;

    if (!getDevice(d.path, current) || !sameDevice(d, current))
        return fail("DEVICE IDENTITY CHANGED");

    if (!prepareDisk(d))
        return fail("DISK SAFETY CHECK FAILED");

    int readOnly = 0;

    if (ioctl(fd, BLKROGET, &readOnly) != 0 || readOnly)
        return fail("DISK IS READ-ONLY");

    std::vector<unsigned char> buffer(CHUNK, 0);

    clearScreen();
    banner();

    std::cout << "\033[1;33m"
              << "[1/2] OVERWRITING DISK WITH ZEROS"
              << "\033[0m\n\n";

    uint64_t offset = 0;

    while (offset < d.size) {
        const size_t amount = static_cast<size_t>(
            std::min<uint64_t>(CHUNK, d.size - offset));

        if (amount % static_cast<size_t>(d.sector) != 0)
            return fail("SECTOR ALIGNMENT ERROR");

        size_t done = 0;

        while (done < amount) {
            const ssize_t n = pwrite(
                fd,
                buffer.data() + done,
                amount - done,
                static_cast<off_t>(offset + done)
            );

            if (n < 0 && errno == EINTR) continue;

            if (n < 0)
                return fail(
                    std::string("WRITE ERROR: ") + std::strerror(errno)
                );

            if (n == 0)
                return fail("SHORT WRITE");

            done += static_cast<size_t>(n);
        }

        offset += amount;

        std::cout << "\rWriting: "
                  << (offset * 100 / d.size)
                  << "%" << std::flush;
    }

    if (fsync(fd) != 0)
        return fail("FSYNC FAILED");

    if (ioctl(fd, BLKFLSBUF) != 0)
        return fail("CACHE FLUSH FAILED");

    
    clearScreen();
    banner();

    std::cout << "\033[1;33m"
              << "[2/2] VERIFYING ZERO DATA"
              << "\033[0m\n\n";

    offset = 0;

    while (offset < d.size) {
        const size_t amount = static_cast<size_t>(
            std::min<uint64_t>(CHUNK, d.size - offset));

        size_t received = 0;

        while (received < amount) {
            const ssize_t n = pread(
                fd,
                buffer.data() + received,
                amount - received,
                static_cast<off_t>(offset + received)
            );

            if (n < 0 && errno == EINTR) continue;

            if (n < 0)
                return fail(
                    std::string("READ ERROR: ") + std::strerror(errno)
                );

            if (n == 0)
                return fail("SHORT READ");

            received += static_cast<size_t>(n);
        }

        for (size_t i = 0; i < amount; ++i) {
            if (buffer[i] != 0) {
                std::cerr << "\nVERIFY FAILED AT BYTE "
                          << offset + i << "\n";
                close(fd);
                return false;
            }
        }

        offset += amount;

        std::cout << "\rVerifying: "
                  << (offset * 100 / d.size)
                  << "%" << std::flush;
    }

    if (fsync(fd) != 0)
        return fail("FINAL FSYNC FAILED");

    if (ioctl(fd, BLKFLSBUF) != 0)
        return fail("FINAL CACHE FLUSH FAILED");

    close(fd);
    return true;
}

int main() {
    if (geteuid() != 0) {
        std::cerr << "Run as root: sudo ./ximp\n";
        return 1;
    }

    try {
        std::vector<Device> devices = scanDevices();

        showDeviceList(devices);

        if (devices.empty()) {
            std::cout << "\nPress Enter to exit...";
            std::cin.get();
            return 0;
        }

        size_t selection = 0;

        if (!(std::cin >> selection)) {
            std::cerr << "\nInvalid selection.\n";
            return 1;
        }

        
        if (selection == 0)
            return 0;

        if (selection > devices.size()) {
            std::cerr << "\nInvalid disk number.\n";
            return 1;
        }

        
        std::cin.ignore(
            std::numeric_limits<std::streamsize>::max(), '\n'
        );

        const Device disk = devices[selection - 1];

        const std::string status = safetyStatus(disk);

        if (status != "AVAILABLE") {
            std::cerr << "\nERROR: SELECTED DISK IS BLOCKED: "
                      << status << "\n";
            return 1;
        }

        
        clearScreen();
        banner();

        std::cout << "SELECTED DEVICE\n\n"
                  << "  DEVICE      : " << disk.path << "\n"
                  << "  MODEL       : " << disk.model << "\n"
                  << "  SERIAL      : " << disk.serial << "\n"
                  << "  CAPACITY    : " << humanSize(disk.size) << "\n"
                  << "  TRANSPORT   : " << disk.transport << "\n"
                  << "  SECTOR      : " << disk.sector << " bytes\n"
                  << "  PARTITIONS  : " << disk.partitions << "\n\n"
                  << "----------------------------------------\n\n"
                  << "\033[1;31m"
                  << "WARNING: ALL DATA ON THIS DISK WILL BE LOST!"
                  << "\033[0m\n"
                  << "Do you want to continue? [y/N]: "
                  << std::flush;

        std::string answer;
        std::getline(std::cin, answer);

        if (answer != "y" && answer != "Y") {
            clearScreen();
            banner();
            std::cout << "Cancelled.\n";
            return 0;
        }

        Device current;

        if (!getDevice(disk.path, current) ||
            !sameDevice(disk, current)) {
            clearScreen();
            banner();
            std::cerr << "ERROR: DEVICE IDENTITY CHANGED.\n";
            return 1;
        }

        if (safetyStatus(disk) != "AVAILABLE" ||
            !prepareDisk(disk)) {
            clearScreen();
            banner();
            std::cerr << "\nPreparation failed. No wipe performed.\n";
            return 1;
        }

        if (!getDevice(disk.path, current) ||
            !sameDevice(disk, current)) {
            clearScreen();
            banner();
            std::cerr << "ERROR: DEVICE CHANGED.\n";
            return 1;
        }

        if (!writeZerosAndVerify(disk)) {
            clearScreen();
            banner();
            std::cerr << "\n\033[1;31m"
                      << "XIMP WIPE FAILED - VERIFY NOT PASSED"
                      << "\033[0m\n";
            return 1;
        }

        
        clearScreen();
        banner();

        std::cout << "\033[1;32m"
                  << "----------------------------------------\n"
                  << "          XIMP CLEAN COMPLETED\n"
                  << "----------------------------------------\n"
                  << "\033[0m";

        return 0;
    }
    catch (const std::exception& e) {
        clearScreen();
        banner();
        std::cerr << "\nXIMP ERROR: " << e.what() << "\n";
        return 1;
    }
}
