#include "display.hpp"
#include "logger.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <glob.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <xf86drm.h>

namespace {

constexpr const char* kVkmsConfigRoot = "/sys/kernel/config/vkms";
constexpr const char* kVkmsConfigDevice = "/sys/kernel/config/vkms/s2d_vkms";

struct VirtualDisplayState {
    bool active = false;
    bool created_configfs = false;
    bool module_loaded_by_us = false;
    std::string card_path;
};

VirtualDisplayState g_state;

bool pathExists(const std::string& path) {
    struct stat st = {};
    return stat(path.c_str(), &st) == 0;
}

bool isDir(const std::string& path) {
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0)
        return false;
    return S_ISDIR(st.st_mode);
}

bool writeFile(const std::string& path, const std::string& value) {
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t n = write(fd, value.data(), value.size());
    int saved = errno;
    close(fd);
    errno = saved;
    return n == (ssize_t)value.size();
}

bool mkdirIfNeeded(const std::string& path) {
    if (isDir(path))
        return true;
    if (mkdir(path.c_str(), 0755) == 0)
        return true;
    return errno == EEXIST && isDir(path);
}

int runCommand(const std::vector<std::string>& args, bool quiet = true) {
    if (args.empty())
        return -1;
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        if (quiet) {
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args)
            argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

bool runCommandCapture(const std::vector<std::string>& args, std::string& out) {
    out.clear();
    if (args.empty())
        return false;
    int fds[2];
    if (pipe(fds) != 0)
        return false;
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    if (pid == 0) {
        dup2(fds[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(fds[0]);
        close(fds[1]);
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args)
            argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(fds[1]);
    char buf[4096];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0)
        out.append(buf, (size_t)n);
    close(fds[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

std::string stripAnsi(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\x1b' && i + 1 < s.size() && s[i + 1] == '[') {
            i += 2;
            while (i < s.size() && !(s[i] >= '@' && s[i] <= '~'))
                ++i;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

bool tryKscreenSetMode(const std::string& name, uint16_t w, uint16_t h) {
    std::string listing;
    std::vector<std::string> query_args;
    query_args.emplace_back("kscreen-doctor");
    query_args.emplace_back("-o");
    if (!runCommandCapture(query_args, listing))
        return false;
    listing = stripAnsi(listing);

    std::string mode_idx;
    bool in_output = false;
    size_t pos = 0;
    while (pos < listing.size()) {
        size_t eol = listing.find('\n', pos);
        if (eol == std::string::npos)
            eol = listing.size();
        std::string line = listing.substr(pos, eol - pos);
        pos = eol + 1;

        if (line.rfind("Output:", 0) == 0) {
            in_output = line.find(" " + name + " ") != std::string::npos;
            continue;
        }
        if (!in_output || line.find("Modes:") == std::string::npos)
            continue;

        std::string needle = std::to_string((unsigned)w) + "x" +
                             std::to_string((unsigned)h) + "@";
        size_t p = line.find(needle);
        if (p != std::string::npos) {
            size_t colon = line.rfind(':', p);
            if (colon != std::string::npos) {
                size_t start = colon;
                while (start > 0 && std::isdigit((unsigned char)line[start - 1]))
                    --start;
                if (start < colon)
                    mode_idx = line.substr(start, colon - start);
            }
        }
        break;
    }
    if (mode_idx.empty())
        return false;
    return runCommand({ "kscreen-doctor", "output." + name + ".mode." + mode_idx }) == 0;
}

} // namespace

bool setDisplayMode(const std::string& output_name, uint16_t width, uint16_t height) {
    if (output_name.empty() || width == 0 || height == 0)
        return false;
    if (tryKscreenSetMode(output_name, width, height))
        return true;
    const char* display = std::getenv("DISPLAY");
    if (display && *display) {
        std::string res = std::to_string((unsigned)width) + "x" +
                          std::to_string((unsigned)height);
        if (runCommand({ "xrandr", "--output", output_name, "--mode", res }) == 0)
            return true;
    }
    return false;
}

namespace {

std::string findVkmsCard() {
    glob_t g;
    std::string result;
    if (glob("/dev/dri/card*", 0, nullptr, &g) == 0) {
        std::vector<std::string> paths;
        for (size_t i = 0; i < g.gl_pathc; i++)
            paths.push_back(g.gl_pathv[i]);
        std::sort(paths.begin(), paths.end());
        for (const auto& path : paths) {
            int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
            if (fd < 0)
                fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0)
                continue;
            drmVersionPtr v = drmGetVersion(fd);
            bool is_vkms = false;
            if (v) {
                if (v->name && std::strcmp(v->name, "vkms") == 0)
                    is_vkms = true;
                drmFreeVersion(v);
            }
            close(fd);
            if (is_vkms) {
                result = path;
                break;
            }
        }
        globfree(&g);
    }
    return result;
}

void removeSymlinkIfExists(const std::string& path) {
    if (pathExists(path))
        unlink(path.c_str());
}

void removeConfigfsTree(const std::string& dev) {
    const std::string enabled = dev + "/enabled";
    if (pathExists(enabled))
        writeFile(enabled, "0");

    removeSymlinkIfExists(dev + "/connectors/conn0/possible_encoders/enc0");
    removeSymlinkIfExists(dev + "/encoders/enc0/possible_crtcs/crtc0");
    removeSymlinkIfExists(dev + "/planes/primary0/possible_crtcs/crtc0");

    // Remove all files/links under possible_* groups that may have been left by
    // an earlier partially-created device, then remove groups bottom-up.
    for (const char* base : { "/planes", "/encoders", "/connectors" }) {
        std::string dir = dev + base;
        if (!isDir(dir))
            continue;
        glob_t g;
        std::string pattern = dir + "/*";
        if (glob(pattern.c_str(), 0, nullptr, &g) == 0) {
            std::vector<std::string> children;
            for (size_t i = 0; i < g.gl_pathc; i++)
                children.push_back(g.gl_pathv[i]);
            for (const auto& child : children) {
                if (!isDir(child))
                    continue;
                for (const char* sub : { "/possible_crtcs", "/possible_encoders" }) {
                    std::string subdir = child + sub;
                    if (!isDir(subdir))
                        continue;
                    glob_t sg;
                    std::string sp = subdir + "/*";
                    if (glob(sp.c_str(), 0, nullptr, &sg) == 0) {
                        for (size_t j = 0; j < sg.gl_pathc; j++)
                            unlink(sg.gl_pathv[j]);
                        globfree(&sg);
                    }
                }
            }
            globfree(&g);
        }
    }

    rmdir((dev + "/connectors/conn0").c_str());
    rmdir((dev + "/encoders/enc0").c_str());
    rmdir((dev + "/crtcs/crtc0").c_str());
    rmdir((dev + "/planes/primary0").c_str());
    rmdir(dev.c_str());
}

bool createConfigfsDevice() {
    std::string dev = kVkmsConfigDevice;
    if (pathExists(dev))
        removeConfigfsTree(dev);

    if (!mkdirIfNeeded(dev)) {
        s2d::log("[display] VKMS configfs: cannot create device directory %s: %s",
                 dev.c_str(), std::strerror(errno));
        return false;
    }

    const std::string crtc = dev + "/crtcs/crtc0";
    const std::string enc = dev + "/encoders/enc0";
    const std::string conn = dev + "/connectors/conn0";
    const std::string plane = dev + "/planes/primary0";

    // Some kernels expose the default subgroups immediately; make sure they
    // exist and fail cleanly if the configfs ABI differs.
    for (const std::string& d : { dev + "/crtcs", dev + "/encoders",
                                  dev + "/connectors", dev + "/planes" }) {
        if (!isDir(d)) {
            s2d::log("[display] VKMS configfs: missing default group %s", d.c_str());
            removeConfigfsTree(dev);
            return false;
        }
    }

    if (!mkdirIfNeeded(crtc) || !mkdirIfNeeded(enc) || !mkdirIfNeeded(conn) ||
        !mkdirIfNeeded(plane)) {
        s2d::log("[display] VKMS configfs: failed to create groups: %s", std::strerror(errno));
        removeConfigfsTree(dev);
        return false;
    }

    // DRM_PLANE_TYPE_PRIMARY = 1.
    if (!writeFile(plane + "/type", "1")) {
        s2d::log("[display] VKMS configfs: failed to set plane type: %s", std::strerror(errno));
        removeConfigfsTree(dev);
        return false;
    }
    // connector_status_connected = 1.
    if (!writeFile(conn + "/status", "1")) {
        s2d::log("[display] VKMS configfs: failed to set connector status: %s", std::strerror(errno));
        removeConfigfsTree(dev);
        return false;
    }

    // Configfs resolves the symlink target at syscall time, so absolute target
    // paths work regardless of the process working directory.
    if (symlink(crtc.c_str(), (plane + "/possible_crtcs/crtc0").c_str()) != 0 ||
        symlink(crtc.c_str(), (enc + "/possible_crtcs/crtc0").c_str()) != 0 ||
        symlink(enc.c_str(), (conn + "/possible_encoders/enc0").c_str()) != 0) {
        s2d::log("[display] VKMS configfs: failed to link pipeline: %s", std::strerror(errno));
        removeConfigfsTree(dev);
        return false;
    }

    if (!writeFile(dev + "/enabled", "1")) {
        s2d::log("[display] VKMS configfs: failed to enable device: %s", std::strerror(errno));
        removeConfigfsTree(dev);
        return false;
    }
    return true;
}

bool waitForVkmsCard(std::string& out_path, int timeout_ms) {
    int waited = 0;
    while (waited <= timeout_ms) {
        std::string card = findVkmsCard();
        if (!card.empty()) {
            out_path = card;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        waited += 100;
    }
    return false;
}

} // namespace

bool ensureVirtualDisplay() {
    if (g_state.active && !findVkmsCard().empty())
        return true;

    // A default VKMS card (loaded by setup-linux.sh loading 'vkms') can be used
    // directly without root; prefer it over creating a second configfs device.
    std::string existing = findVkmsCard();
    if (!existing.empty()) {
        g_state.active = true;
        g_state.card_path = existing;
        s2d::log("[display] Using existing VKMS card %s", existing.c_str());
        return true;
    }

    bool module_present = pathExists("/sys/module/vkms");
    if (!module_present) {
        // As root, prefer loading without the default VKMS device so we can
        // create a named configfs device and remove exactly what we created.
        int rc = runCommand({ "modprobe", "vkms", "create_default_dev=0" });
        module_present = pathExists("/sys/module/vkms");
        if (!(rc == 0 && module_present)) {
            // Older kernels may not know create_default_dev=0; load normally.
            rc = runCommand({ "modprobe", "vkms" });
            module_present = pathExists("/sys/module/vkms");
        }
        if (module_present)
            g_state.module_loaded_by_us = true;
    }

    if (module_present) {
        // Configfs attribute files are always root-owned, so per-app device
        // creation only works when running elevated.
        if (geteuid() == 0) {
            if (!isDir(kVkmsConfigRoot) && isDir("/sys/kernel/config"))
                runCommand({ "mount", "-t", "configfs", "none", "/sys/kernel/config" });
            if (isDir(kVkmsConfigRoot)) {
                if (createConfigfsDevice()) {
                    g_state.created_configfs = true;
                    std::string card;
                    if (waitForVkmsCard(card, 3000)) {
                        g_state.active = true;
                        g_state.card_path = card;
                        s2d::log("[display] VKMS configfs device s2d_vkms ready on %s", card.c_str());
                        return true;
                    }
                    s2d::log("[display] VKMS configfs device enabled but no DRM card appeared");
                } else {
                    s2d::log("[display] VKMS configfs device creation failed; "
                             "trying default VKMS card");
                }
            }
        }
        std::string card;
        if (waitForVkmsCard(card, 1500)) {
            g_state.active = true;
            g_state.card_path = card;
            s2d::log("[display] Using %s VKMS card %s",
                     g_state.module_loaded_by_us ? "default" : "existing", card.c_str());
            return true;
        }
    }

    s2d::log("[display] VKMS virtual display unavailable "
             "(run sudo ./setup-linux.sh to load the vkms module; "
             "stream a real monitor with --monitor <index> otherwise)");
    return false;
}

void cleanupVirtualDisplay() {
    if (g_state.created_configfs) {
        removeConfigfsTree(kVkmsConfigDevice);
        g_state.created_configfs = false;
        s2d::log("[display] Destroyed VKMS configfs device s2d_vkms");
    }
    if (g_state.module_loaded_by_us) {
        runCommand({ "modprobe", "-r", "vkms" });
        g_state.module_loaded_by_us = false;
    }
    g_state.active = false;
    g_state.card_path.clear();
}

std::string activeVirtualDisplayCard() {
    if (!g_state.card_path.empty() && pathExists(g_state.card_path))
        return g_state.card_path;
    return findVkmsCard();
}

bool virtualDisplayManagedByApp() {
    return g_state.created_configfs || g_state.module_loaded_by_us;
}
