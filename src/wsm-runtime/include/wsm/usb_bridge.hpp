#pragma once
// Gives Apple devices (iPhone, iPad) and USB Bluetooth adapters to macOS through QEMU's usb-host.
//
// An iPhone resets and comes back at a new USB address while it pairs ("Trust This Computer"),
// when usbmuxd switches its configuration and after every unlock prompt. A usb-host device bound
// to the old bus and address then never sees it again, so Finder, Xcode and 3uTools in macOS
// found no device. A device that is alone of its kind is therefore given by vendor and product
// id only: QEMU follows it to any address. Two identical devices still go by bus and address.
//
// iPhones and iPads connect by themselves while macOS runs, as they do on a Mac; Disconnect in
// Settings keeps that one with Windows until it is unplugged. Bluetooth adapters stay manual:
// Windows loses the adapter while macOS has it.
#include "wsm/usb_passthrough.hpp"
#include "wsm/qmp_unix.hpp"

#include <fstream>
#include <filesystem>
#include <cstdlib>
#include <algorithm>
#include <cctype>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace wsm::runtime {

class UsbBridge {
public:
    explicit UsbBridge(std::string root) : root_(std::move(root)) {}
    ~UsbBridge() {
        request_driver_session_stop();
        if (driver_process_) CloseHandle(driver_process_);
    }

    static bool is_ios_device(const UsbAppleDevice& d) {
        // Apple's iPhone, iPod touch and iPad product ids are 0x1290-0x12af.
        return !d.bluetooth && d.vendor == 0x05ac && d.product >= 0x1290 && d.product <= 0x12af;
    }

    std::string list_json() {
        std::lock_guard<std::mutex> lk(mu_);
        refresh_pid();
        std::vector<UsbAppleDevice> devices;
        if (!enumerate_apple_usb(root_, devices)) return {};
        std::ostringstream out;
        out << "{\"ok\":true,\"devices\":[";
        bool first = true;
        for (const auto& d : devices) {
            if (!first) out << ',';
            first = false;
            out << "{\"bus\":" << d.bus << ",\"address\":" << d.address << ",\"product\":" << d.product
                << ",\"vendor\":" << d.vendor << ",\"kind\":\"" << (d.bluetooth ? "bluetooth" : "apple") << "\""
                << ",\"auto\":" << (is_ios_device(d) ? "true" : "false")
                << ",\"attached\":" << (attached_.count(key(d, devices)) ? "true" : "false") << '}';
        }
        out << "]}";
        return out.str();
    }

    // false: the device isn't there or QEMU refused it; error says which.
    bool change(bool attach, unsigned bus, unsigned address, unsigned product, unsigned vendor, std::string& error) {
        std::lock_guard<std::mutex> lk(mu_);
        refresh_pid();
        std::vector<UsbAppleDevice> devices;
        if (!enumerate_apple_usb(root_, devices)) { error = "USB support is unavailable in this runtime."; return false; }
        const UsbAppleDevice* found = nullptr;
        for (const auto& d : devices)
            if (d.bus == bus && d.address == address && d.product == product && d.vendor == vendor) found = &d;
        if (!found || pid_.empty() || setup_running()) { error = "Device unavailable. Refresh the list and start macOS."; return false; }
        const std::string k = key(*found, devices);
        if (attach) {
            manual_off_.erase(k);
            if (is_ios_device(*found) && !ensure_driver_session(*found, error)) return false;
            if (attached_.count(k)) return true;
            return attach_locked(*found, devices, error);
        }
        if (is_ios_device(*found)) manual_off_.insert(k);
        auto it = attached_.find(k);
        if (it == attached_.end()) {
            if (is_ios_device(*found)) request_driver_session_stop();
            return true;
        }
        std::string result;
        wsm::core::QmpUnixClient qmp(qmp_path());
        const bool ok = qmp.execute("{\"execute\":\"device_del\",\"arguments\":{\"id\":\"" + it->second + "\"}}", result, 10000) &&
                        result.find("\"return\"") != std::string::npos;
        if (!ok) { error = "Could not disconnect the device."; return false; }
        attached_.erase(it);
        if (is_ios_device(*found)) request_driver_session_stop();
        return true;
    }

    // Every few seconds while macOS runs: connect iPhones and iPads that appeared, forget unplugged ones.
    void tick() {
        std::lock_guard<std::mutex> lk(mu_);
        refresh_pid();
        if (pid_.empty() || setup_running()) return;
        std::vector<UsbAppleDevice> devices;
        if (!enumerate_apple_usb(root_, devices)) return;
        std::set<std::string> present;
        for (const auto& d : devices) present.insert(key(d, devices));
        for (auto it = manual_off_.begin(); it != manual_off_.end();) it = present.count(*it) ? std::next(it) : manual_off_.erase(it);
        // A failed attach is throttled to three attempts while the device remains plugged in.
        // Clear that throttle when the device disappears so a later replug gets a fresh retry budget.
        for (auto it = failures_.begin(); it != failures_.end();)
            it = present.count(it->first) ? std::next(it) : failures_.erase(it);
        if (!driver_failed_instance_.empty()) {
            const bool failed_device_present = std::any_of(devices.begin(), devices.end(), [&](const UsbAppleDevice& d) {
                return d.instance_id == driver_failed_instance_;
            });
            if (!failed_device_present) {
                driver_failed_instance_.clear();
                driver_last_error_.clear();
            }
        }
        update_driver_heartbeat();
        for (const auto& d : devices) {
            const std::string k = key(d, devices);
            if (!is_ios_device(d) || attached_.count(k) || manual_off_.count(k)) continue;
            auto& tries = failures_[k];
            if (tries >= 3) continue;   // a device QEMU keeps refusing: Settings says why
            std::string error;
            if (attach_locked(d, devices, error)) tries = 0;
            else if (error.rfind("usb-driver-session-pending:", 0) != 0) ++tries;
        }
    }

private:
    std::string qmp_path() const { return root_ + "\\runtime\\reims-ctl\\vms\\wsm-default\\qmp.sock"; }
    bool setup_running() const {
        std::ifstream f(root_ + "\\runtime\\config\\setup-running");
        return f.good();
    }
    void refresh_pid() {
        std::ifstream f(root_ + "\\runtime\\reims-ctl\\vms\\wsm-default\\qemu.pid", std::ios::binary);
        std::string pid((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        while (!pid.empty() && std::isspace(static_cast<unsigned char>(pid.back()))) pid.pop_back();
        const auto first = std::find_if_not(pid.begin(), pid.end(), [](unsigned char ch) { return std::isspace(ch); });
        pid.erase(pid.begin(), first);
        // QMP devices and the elevated USB filter session belong to one QEMU process.
        if (pid != pid_) {
            if (!pid_.empty()) request_driver_session_stop();
            attached_.clear();
            failures_.clear();
            pid_ = pid;
        }
    }
    static bool unique(const UsbAppleDevice& d, const std::vector<UsbAppleDevice>& all) {
        unsigned same = 0;
        for (const auto& o : all) if (o.vendor == d.vendor && o.product == d.product) ++same;
        return same == 1;
    }
    static std::string key(const UsbAppleDevice& d, const std::vector<UsbAppleDevice>& all) {
        if (d.vendor == 0x05ac && !d.instance_id.empty())
            return std::to_string(d.vendor) + ":" + std::to_string(d.product) + "@" + d.instance_id;
        std::string k = std::to_string(d.vendor) + ":" + std::to_string(d.product);
        if (!unique(d, all)) k += "@" + std::to_string(d.bus) + "-" + std::to_string(d.address);
        return k;
    }
    static std::string json_escape(const std::string& value) {
        std::string out;
        for (unsigned char ch : value) {
            if (ch == 0x5c || ch == 0x22) {
                out.push_back(static_cast<char>(0x5c));
                out.push_back(static_cast<char>(ch));
            } else if (ch < 0x20) {
                const char* hex = "0123456789abcdef";
                out.push_back(static_cast<char>(0x5c));
                out += "u00";
                out.push_back(hex[ch >> 4]);
                out.push_back(hex[ch & 15]);
            } else {
                out.push_back(static_cast<char>(ch));
            }
        }
        return out;
    }

    bool attach_locked(const UsbAppleDevice& d, const std::vector<UsbAppleDevice>& all, std::string& error) {
        if (is_ios_device(d) && !ensure_driver_session(d, error)) return false;
        const std::string k = key(d, all);
        const std::string qid = "wsmusb_" + std::to_string(d.vendor) + "_" + std::to_string(d.product) + "_" +
                                std::to_string(d.bus) + "_" + std::to_string(d.address);
        std::string args = "\"driver\":\"usb-host\",\"bus\":\"xhci.0\",\"id\":\"" + qid + "\",\"vendorid\":" +
                           std::to_string(d.vendor) + ",\"productid\":" + std::to_string(d.product);
        if (is_ios_device(d)) {
            if (d.instance_id.empty()) {
                error = "Windows could not read the iPhone's exact USB instance ID. The native Reims libusb backend is required; UsbDk enumeration cannot supply it.";
                return false;
            }
            args += ",\"host-instance-id\":\"" + json_escape(d.instance_id) + "\"";
        } else if (!unique(d, all)) {
            args += ",\"hostbus\":" + std::to_string(d.bus) + ",\"hostaddr\":" + std::to_string(d.address);
        }
        std::string result;
        wsm::core::QmpUnixClient qmp(qmp_path());
        const bool ok = qmp.execute("{\"execute\":\"device_add\",\"arguments\":{" + args + "}}", result, 10000) &&
                        result.find("\"return\"") != std::string::npos;
        if (!ok) {
            error = "Could not connect the device. Windows may be using it (close iTunes, Apple Devices or 3uTools "
                    "on Windows), or the signed Reims USB driver session is not active.";
            return false;
        }
        attached_[k] = qid;
        return true;
    }

    static std::string quote_windows_arg(const std::string& value) {
        std::string out = "\"";
        size_t slashes = 0;
        for (char ch : value) {
            if (ch == '\\') { ++slashes; continue; }
            if (ch == '"') {
                out.append(slashes * 2 + 1, '\\');
                out.push_back('"');
            } else {
                out.append(slashes, '\\');
                out.push_back(ch);
            }
            slashes = 0;
        }
        out.append(slashes * 2, '\\');
        out.push_back('"');
        return out;
    }

    static std::string read_json_string(const std::string& path, const std::string& key_name) {
        std::ifstream f(path, std::ios::binary);
        if (!f) return {};
        const std::string json((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const std::string key = "\"" + key_name + "\":\"";
        const auto start = json.find(key);
        if (start == std::string::npos) return {};
        const auto value_start = start + key.size();
        const auto end = json.find('"', value_start);
        return end == std::string::npos ? std::string{} : json.substr(value_start, end - value_start);
    }

    void update_driver_heartbeat() {
        if (driver_heartbeat_.empty() || !driver_process_) return;
        std::ofstream heartbeat(driver_heartbeat_, std::ios::binary | std::ios::trunc);
        if (heartbeat) heartbeat << GetTickCount64() << '\n';
    }

    void request_driver_session_stop() {
        if (!driver_process_ || driver_stop_requested_ || driver_stop_file_.empty()) return;
        std::ofstream stop(driver_stop_file_, std::ios::binary | std::ios::trunc);
        if (stop) {
            stop << "stop\n";
            driver_stop_requested_ = true;
        }
    }

    bool ensure_driver_session(const UsbAppleDevice& d, std::string& error) {
        if (d.instance_id == driver_failed_instance_) {
            error = driver_last_error_.empty() ? "The Windows USB driver session failed; unplug and reconnect the iPhone before retrying." : driver_last_error_;
            return false;
        }
        if (d.instance_id.empty()) {
            error = "Windows could not read the iPhone's exact USB instance ID. The native Reims libusb backend is required.";
            return false;
        }
        if (driver_process_) {
            update_driver_heartbeat();
            DWORD code = 0;
            if (GetExitCodeProcess(driver_process_, &code) && code == STILL_ACTIVE) {
                if (driver_instance_id_ != d.instance_id) {
                    error = "Another Apple USB driver session is already active. Disconnect it before selecting a different iPhone.";
                    return false;
                }
                const std::string phase = read_json_string(driver_state_file_, "phase");
                if (phase == "ready" && !driver_stop_requested_) return true;
                if (phase == "error") {
                    const std::string message = read_json_string(driver_state_file_, "message");
                    error = message.empty() ? "The elevated Windows USB driver session failed." : message;
                    return false;
                }
                error = driver_stop_requested_
                    ? "usb-driver-session-pending: Windows is restoring the original USB driver; unplug the iPhone when requested."
                    : "usb-driver-session-pending: approve the Windows prompt and unplug/reconnect the iPhone when requested.";
                return false;
            }
            const std::string final_phase = read_json_string(driver_state_file_, "phase");
            if (final_phase == "error") {
                driver_failed_instance_ = driver_instance_id_;
                driver_last_error_ = read_json_string(driver_state_file_, "message");
                if (driver_last_error_.empty()) driver_last_error_ = "The elevated Windows USB driver session failed; unplug and reconnect the iPhone before retrying.";
            }
            CloseHandle(driver_process_);
            driver_process_ = nullptr;
            const bool failed = !driver_failed_instance_.empty();
            driver_instance_id_.clear();
            driver_stop_requested_ = false;
            driver_state_file_.clear();
            driver_stop_file_.clear();
            driver_heartbeat_.clear();
            if (failed) {
                error = driver_last_error_;
                return false;
            }
        }
        if (pid_.empty()) {
            error = "Device unavailable. Refresh the list and start macOS.";
            return false;
        }
        unsigned long qemu_pid = 0;
        try { qemu_pid = std::stoul(pid_); } catch (...) {
            error = "WSM could not read the active QEMU process ID.";
            return false;
        }

        const std::string driver_root = root_ + "\\runtime\\reims-ctl\\qemu\\current\\driver";
        const std::string python = driver_root + "\\python\\python.exe";
        const std::string script = driver_root + "\\wsm-usb-driver-session.py";
        const std::string driver_dir = driver_root + "\\amd64";
        if (GetFileAttributesA(python.c_str()) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesA(script.c_str()) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesA((driver_root + "\\driver_pipe.py").c_str()) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesA((root_ + "\\runtime\\reims-ctl\\qemu\\current\\deps\\powershell\\pwsh.exe").c_str()) == INVALID_FILE_ATTRIBUTES) {
            error = "The packaged Windows USB supervisor, Python runtime or PowerShell 7 is missing.";
            return false;
        }

        const std::string state_dir = root_ + "\\runtime\\config\\usb";
        std::error_code ec;
        std::filesystem::create_directories(state_dir, ec);
        if (ec) {
            error = "WSM could not create the USB driver-session state directory.";
            return false;
        }
        driver_state_file_ = state_dir + "\\driver-session.json";
        driver_stop_file_ = state_dir + "\\driver-session.stop";
        driver_heartbeat_ = state_dir + "\\driver-session.heartbeat";
        std::filesystem::remove(driver_state_file_, ec);
        ec.clear();
        std::filesystem::remove(driver_stop_file_, ec);
        ec.clear();
        update_driver_heartbeat();
        if (!std::filesystem::exists(driver_heartbeat_)) {
            std::ofstream heartbeat(driver_heartbeat_, std::ios::binary);
            if (!heartbeat) {
                error = "WSM could not create the USB driver-session heartbeat.";
                return false;
            }
        }

        std::string command = quote_windows_arg(python) + " " + quote_windows_arg(script) +
            " --instance-id " + quote_windows_arg(d.instance_id) +
            " --driver-dir " + quote_windows_arg(driver_dir) +
            " --state-file " + quote_windows_arg(driver_state_file_) +
            " --stop-file " + quote_windows_arg(driver_stop_file_) +
            " --heartbeat " + quote_windows_arg(driver_heartbeat_) +
            " --parent-pid " + std::to_string(GetCurrentProcessId()) +
            " --qemu-pid " + std::to_string(qemu_pid) +
            " --heartbeat-timeout 10.0";
        std::vector<char> mutable_command(command.begin(), command.end());
        mutable_command.push_back('\0');
        STARTUPINFOA startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESHOWWINDOW;
        startup.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION process{};
        if (!CreateProcessA(python.c_str(), mutable_command.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW, nullptr, driver_root.c_str(), &startup, &process)) {
            error = "WSM could not start its packaged Windows USB supervisor (Windows error " +
                    std::to_string(GetLastError()) + ").";
            return false;
        }
        CloseHandle(process.hThread);
        driver_process_ = process.hProcess;
        driver_instance_id_ = d.instance_id;
        driver_stop_requested_ = false;
        update_driver_heartbeat();
        error = "usb-driver-session-pending: approve the Windows prompt and unplug/reconnect the iPhone when requested.";
        return false;
    }

    std::string root_;
    std::mutex mu_;
    std::string pid_;
    std::map<std::string, std::string> attached_;   // key -> QMP id
    std::set<std::string> manual_off_;
    std::map<std::string, int> failures_;
    HANDLE driver_process_ = nullptr;
    std::string driver_instance_id_;
    std::string driver_state_file_;
    std::string driver_stop_file_;
    std::string driver_heartbeat_;
    bool driver_stop_requested_ = false;
    std::string driver_failed_instance_;
    std::string driver_last_error_;
};

}  // namespace wsm::runtime
