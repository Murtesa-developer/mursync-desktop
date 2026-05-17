#include <iostream>
#include <string>
#include <cstring>
#include <thread>
#include <vector>
#include <map>
#include <sstream>
#include <chrono>
#include <atomic>
#include <mutex>
#include <fstream>
#include <cstdlib>
#include <memory>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>

#include <gtk/gtk.h>

class SimpleJsonConfig {
public:
    struct Settings {
        bool allow_dnd_control = true;
        bool allow_lock_control = true;
        bool lock_screen_on_disconnect = false;
        int server_port = 8022;
    };

    static bool load(const std::string& filename, Settings& settings) {
        std::ifstream file(filename);
        if (!file.is_open()) return false;

        std::string content((std::istreambuf_iterator<char>(file)),
                             std::istreambuf_iterator<char>());

        auto find_bool = [&](const std::string& key, bool& out) {
            size_t pos = content.find("\"" + key + "\"");
            if (pos != std::string::npos) {
                size_t colon = content.find(':', pos);
                size_t val_start = content.find_first_not_of(" \t\n\r", colon + 1);
                if (val_start != std::string::npos) {
                    out = (content[val_start] == 't');
                }
            }
        };

        auto find_int = [&](const std::string& key, int& out) {
            size_t pos = content.find("\"" + key + "\"");
            if (pos != std::string::npos) {
                size_t colon = content.find(':', pos);
                size_t val_start = content.find_first_not_of(" \t\n\r", colon + 1);
                if (val_start != std::string::npos)
                    out = std::stoi(content.substr(val_start));
            }
        };

        find_bool("allow_dnd_control", settings.allow_dnd_control);
        find_bool("allow_lock_control", settings.allow_lock_control);
        find_bool("lock_screen_on_disconnect", settings.lock_screen_on_disconnect);
        find_int("server_port", settings.server_port);
        return true;
    }

    static bool save(const std::string& filename, const Settings& settings) {
        std::ofstream file(filename);
        if (!file.is_open()) return false;

        file << "{\n"
             << "  \"allow_dnd_control\": " << (settings.allow_dnd_control ? "true" : "false") << ",\n"
             << "  \"allow_lock_control\": " << (settings.allow_lock_control ? "true" : "false") << ",\n"
             << "  \"lock_screen_on_disconnect\": " << (settings.lock_screen_on_disconnect ? "true" : "false") << ",\n"
             << "  \"server_port\": " << settings.server_port << "\n"
             << "}\n";
        return true;
    }
};

class ClientSession {
public:
    int socket_fd;
    std::string token;
    std::string desktop_env;
    std::atomic<bool> authenticated;
    std::chrono::steady_clock::time_point last_heartbeat;
    std::string client_ip;
    std::atomic<bool> alive;

    ClientSession(int fd, const std::string& ip)
        : socket_fd(fd), authenticated(false), client_ip(ip), alive(true) {
        updateHeartbeat();
    }

    void updateHeartbeat() {
        last_heartbeat = std::chrono::steady_clock::now();
    }

    bool isHeartbeatExpired() {
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - last_heartbeat);
        return elapsed.count() > 50;
    }
};

class DesktopServerGUI {
private:
    int server_fd;
    std::map<int, ClientSession*> clients;
    std::mutex clients_mutex;
    std::atomic<bool> running;
    std::thread heartbeat_thread;
    std::thread accept_thread;

    bool allow_dnd_control;
    bool allow_lock_control;
    bool lock_screen_on_disconnect;
    int server_port;
    std::mutex settings_mutex;
    std::string config_file = "mursync_config.json";

    bool screen_locked;
    std::mutex lock_mutex;

    GtkWidget *status_label;
    GtkWidget *device_info_label;
    GtkWidget *allow_dnd_switch;
    GtkWidget *allow_lock_switch;
    GtkWidget *lock_on_disconnect_switch;
    GtkWidget *lock_screen_button;

    guint update_ui_source_id;

public:
    DesktopServerGUI()
        : server_fd(-1), running(true), allow_dnd_control(true),
          allow_lock_control(true), lock_screen_on_disconnect(false),
          server_port(8022), update_ui_source_id(0), screen_locked(false) {
        loadConfig();
    }

    ~DesktopServerGUI() {
        running = false;
        {
            std::lock_guard<std::mutex> lock(clients_mutex);
            for (auto& p : clients) {
                p.second->alive = false;
                shutdown(p.first, SHUT_RDWR);
                close(p.first);
            }
        }
        if (accept_thread.joinable()) accept_thread.join();
        if (heartbeat_thread.joinable()) heartbeat_thread.join();
        for (auto& p : clients) delete p.second;
        clients.clear();
        if (server_fd >= 0) close(server_fd);
        if (update_ui_source_id > 0) g_source_remove(update_ui_source_id);
    }

    void loadConfig() {
        SimpleJsonConfig::Settings s;
        if (SimpleJsonConfig::load(config_file, s)) {
            allow_dnd_control = s.allow_dnd_control;
            allow_lock_control = s.allow_lock_control;
            lock_screen_on_disconnect = s.lock_screen_on_disconnect;
            server_port = s.server_port;
        }
    }

    void saveConfig() {
        SimpleJsonConfig::Settings s;
        {
            std::lock_guard<std::mutex> lock(settings_mutex);
            s.allow_dnd_control = allow_dnd_control;
            s.allow_lock_control = allow_lock_control;
            s.lock_screen_on_disconnect = lock_screen_on_disconnect;
            s.server_port = server_port;
        }
        SimpleJsonConfig::save(config_file, s);
    }

    bool getAllowDndControl() {
        std::lock_guard<std::mutex> lock(settings_mutex);
        return allow_dnd_control;
    }
    void setAllowDndControl(bool v) {
        {
            std::lock_guard<std::mutex> lock(settings_mutex);
            allow_dnd_control = v;
        }
        saveConfig();
        std::cout << "Allow DND Control: " << v << std::endl;
    }

    bool getAllowLockControl() {
        std::lock_guard<std::mutex> lock(settings_mutex);
        return allow_lock_control;
    }
    void setAllowLockControl(bool v) {
        {
            std::lock_guard<std::mutex> lock(settings_mutex);
            allow_lock_control = v;
        }
        saveConfig();
        std::cout << "Allow Phone to Lock Screen: " << v << std::endl;
    }

    bool getLockScreenOnDisconnect() {
        std::lock_guard<std::mutex> lock(settings_mutex);
        return lock_screen_on_disconnect;
    }
    void setLockScreenOnDisconnect(bool v) {
        {
            std::lock_guard<std::mutex> lock(settings_mutex);
            lock_screen_on_disconnect = v;
        }
        saveConfig();
        std::cout << "Lock Screen on Disconnect: " << v << std::endl;
    }

    bool getDesktopDNDState() {
        FILE* pipe = popen("gsettings get org.gnome.desktop.notifications show-banners 2>/dev/null", "r");
        if (!pipe) return false;
        char buffer[128];
        std::string result;
        while (fgets(buffer, sizeof(buffer), pipe) != nullptr)
            result += buffer;
        pclose(pipe);
        return result.find("false") != std::string::npos;
    }

    bool isScreenLocked() {
        const char* cmd = "gdbus call --session --dest org.gnome.ScreenSaver "
                          "--object-path /org/gnome/ScreenSaver "
                          "--method org.gnome.ScreenSaver.GetActive 2>/dev/null";
        char buffer[128];
        std::string result;
        FILE* pipe = popen(cmd, "r");
        if (!pipe) return false;
        while (fgets(buffer, sizeof(buffer), pipe) != nullptr)
            result += buffer;
        pclose(pipe);
        return result.find("true") != std::string::npos;
    }

    void executeDNDCommand(const std::string& env, bool enable) {
        std::string cmd;
        if (env == "gnome") {
            cmd = enable ? "gsettings set org.gnome.desktop.notifications show-banners false"
                         : "gsettings set org.gnome.desktop.notifications show-banners true";
        } else if (env == "kde") {
            cmd = enable ? "kwriteconfig5 --file kwinrc --group Notification --key Execute false"
                         : "kwriteconfig5 --file kwinrc --group Notification --key Execute true";
        } else return;

        std::string full = "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus "
                           "XDG_RUNTIME_DIR=/run/user/1000 DISPLAY=:0 " + cmd;
        std::cout << "Executing: " << full << std::endl;
        system(full.c_str());
    }

    void lockScreen() {
        if (isScreenLocked()) {
            std::cout << "Screen already locked (D-Bus), skipping." << std::endl;
            return;
        }
        {
            std::lock_guard<std::mutex> lock(lock_mutex);
            if (screen_locked) {
                std::cout << "Internal flag says already locked, skipping." << std::endl;
                return;
            }
            screen_locked = true;
        }
        std::cout << "Locking screen now." << std::endl;
        std::thread([]() {
            system("loginctl lock-session 2>/dev/null || "
                   "gnome-screensaver-command -l 2>/dev/null || "
                   "xdg-screensaver lock 2>/dev/null || "
                   "dm-tool lock 2>/dev/null");
        }).detach();
    }

    bool startServer() {
        server_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (server_fd < 0) return false;

        int opt = 1;
        setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr;
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons(server_port);

        if (bind(server_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) return false;
        if (listen(server_fd, 10) < 0) return false;

        fcntl(server_fd, F_SETFL, O_NONBLOCK);
        std::cout << "Server listening on port " << server_port << std::endl;

        heartbeat_thread = std::thread(&DesktopServerGUI::checkHeartbeats, this);
        accept_thread = std::thread(&DesktopServerGUI::acceptClients, this);
        return true;
    }

    void acceptClients() {
        struct pollfd fds[1];
        fds[0].fd = server_fd;
        fds[0].events = POLLIN;

        while (running) {
            int ret = poll(fds, 1, 1000);
            if (ret > 0 && (fds[0].revents & POLLIN)) {
                struct sockaddr_in client_addr;
                socklen_t len = sizeof(client_addr);
                int client_fd = accept(server_fd, (struct sockaddr*)&client_addr, &len);
                if (client_fd >= 0) {
                    char ip[INET_ADDRSTRLEN];
                    inet_ntop(AF_INET, &client_addr.sin_addr, ip, INET_ADDRSTRLEN);
                    std::cout << "New client from " << ip << std::endl;

                    fcntl(client_fd, F_SETFL, O_NONBLOCK);
                    ClientSession* session = new ClientSession(client_fd, ip);

                    {
                        std::lock_guard<std::mutex> lock(clients_mutex);
                        clients[client_fd] = session;
                    }
                    std::thread(&DesktopServerGUI::handleClient, this, client_fd).detach();
                    updateGUI();
                }
            }
        }
    }

    void handleClient(int client_fd) {
        char buffer[2048];
        std::string partial;

        while (running) {
            {
                std::lock_guard<std::mutex> lock(clients_mutex);
                auto it = clients.find(client_fd);
                if (it == clients.end() || !it->second->alive) break;
            }

            struct pollfd fds[1];
            fds[0].fd = client_fd;
            fds[0].events = POLLIN;
            if (poll(fds, 1, 100) > 0 && (fds[0].revents & POLLIN)) {
                memset(buffer, 0, sizeof(buffer));
                int n = read(client_fd, buffer, sizeof(buffer)-1);
                if (n <= 0) {
                    removeClient(client_fd);
                    break;
                }
                partial += std::string(buffer, n);
                size_t pos;
                while ((pos = partial.find('\n')) != std::string::npos) {
                    std::string msg = partial.substr(0, pos);
                    partial = partial.substr(pos+1);
                    if (!msg.empty()) processMessage(client_fd, msg);
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(clients_mutex);
            auto it = clients.find(client_fd);
            if (it != clients.end() && it->second->alive) {
                it->second->alive = false;
                close(client_fd);
            }
        }
    }

    void processMessage(int client_fd, const std::string& msg) {
        std::cout << "Received: " << msg << std::endl;
        std::vector<std::string> parts = split(msg, '|');
        if (parts.empty()) return;

        std::lock_guard<std::mutex> lock(clients_mutex);
        auto it = clients.find(client_fd);
        if (it == clients.end()) return;
        ClientSession* session = it->second;

        if (parts[0] == "HANDSHAKE" && parts.size() >= 3) {
            session->desktop_env = parts[1];
            session->token = parts[2];
            session->authenticated = true;
            session->updateHeartbeat();
            send(client_fd, "ACK\n", 4, MSG_NOSIGNAL);
            std::cout << "Client authenticated: " << session->desktop_env << std::endl;
            {
                std::lock_guard<std::mutex> lk(lock_mutex);
                screen_locked = false;
            }
            updateGUI();
        }
        else if (parts[0] == "PING") {
            session->updateHeartbeat();
            int dnd_state = getDesktopDNDState() ? 1 : 0;
            int lock_state = isScreenLocked() ? 1 : 0;
            std::string response = "PONG|" + std::to_string(dnd_state) + "|" + std::to_string(lock_state) + "\n";
            send(client_fd, response.c_str(), response.length(), MSG_NOSIGNAL);
        }
        else if (parts[0] == "DND" && parts.size() >= 2 && session->authenticated) {
            if (!getAllowDndControl()) {
                send(client_fd, "ERROR: Not allowed\n", 19, MSG_NOSIGNAL);
                std::cout << "Rejected DND command: disabled by server\n";
                return;
            }
            bool enable = (parts[1] == "true");
            std::string env = session->desktop_env;
            std::thread([this, env, enable]() { executeDNDCommand(env, enable); }).detach();
            send(client_fd, "STATUS:OK\n", 10, MSG_NOSIGNAL);
        }
        else if (parts[0] == "LOCK" && session->authenticated) {
            if (!getAllowLockControl()) {
                send(client_fd, "ERROR: Not allowed\n", 19, MSG_NOSIGNAL);
                std::cout << "Rejected LOCK command: disabled by server\n";
                return;
            }
            std::cout << "Client requested screen lock (allowed)\n";
            std::thread([this]() { lockScreen(); }).detach();
            send(client_fd, "LOCK_ACK\n", 9, MSG_NOSIGNAL);
        }
        else {
            send(client_fd, "ERROR:Unknown command\n", 22, MSG_NOSIGNAL);
        }
    }

    void checkHeartbeats() {
        while (running) {
            std::this_thread::sleep_for(std::chrono::seconds(10));
            std::lock_guard<std::mutex> lock(clients_mutex);
            auto it = clients.begin();
            while (it != clients.end()) {
                if (it->second->isHeartbeatExpired()) {
                    std::cout << "Client heartbeat timeout (no PING for 50 seconds)" << std::endl;
                    int fd = it->first;
                    it->second->alive = false;
                    close(fd);
                    delete it->second;
                    clients.erase(it++);
                    updateGUI();
                } else {
                    ++it;
                }
            }
        }
    }

    void removeClient(int client_fd) {
        bool should_lock = false;
        {
            std::lock_guard<std::mutex> lock(clients_mutex);
            auto it = clients.find(client_fd);
            if (it == clients.end()) return;
            it->second->alive = false;
            delete it->second;
            clients.erase(it);
            should_lock = getLockScreenOnDisconnect() && getAllowDndControl();
        }
        std::cout << "Client removed" << std::endl;
        if (should_lock) {
            lockScreen();
        }
        updateGUI();
    }

    std::vector<std::string> split(const std::string& s, char delim) {
        std::vector<std::string> tokens;
        std::string token;
        std::istringstream ss(s);
        while (std::getline(ss, token, delim))
            tokens.push_back(token);
        return tokens;
    }

    void updateGUI() {
        if (update_ui_source_id != 0) return;
        update_ui_source_id = g_idle_add((GSourceFunc)updateUIIdle, this);
    }

    static gboolean updateUIIdle(gpointer data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(data);
        self->refreshDeviceInfo();
        self->refreshConnectionStatus();
        self->update_ui_source_id = 0;
        return G_SOURCE_REMOVE;
    }

    void refreshDeviceInfo() {
        std::string info = "No device connected";
        std::lock_guard<std::mutex> lock(clients_mutex);
        if (!clients.empty()) {
            auto& p = *clients.begin();
            ClientSession* s = p.second;
            std::stringstream ss;
            ss << "📱 " << s->client_ip << " | " << s->desktop_env
               << " | Token: " << s->token.substr(0,8) << "...";
            info = ss.str();
        }
        gtk_label_set_text(GTK_LABEL(device_info_label), info.c_str());
    }

    void refreshConnectionStatus() {
        bool connected;
        {
            std::lock_guard<std::mutex> lock(clients_mutex);
            connected = !clients.empty();
        }
        const char* text = connected ? "● CONNECTED" : "○ DISCONNECTED";
        gtk_label_set_text(GTK_LABEL(status_label), text);
        GtkCssProvider* prov = gtk_css_provider_new();
        std::string css = connected ? "label { color: #2ecc71; font-weight: bold; }"
                                    : "label { color: #e74c3c; font-weight: bold; }";
        gtk_css_provider_load_from_data(prov, css.c_str(), -1, nullptr);
        GtkStyleContext* ctx = gtk_widget_get_style_context(status_label);
        gtk_style_context_add_provider(ctx, GTK_STYLE_PROVIDER(prov), GTK_STYLE_PROVIDER_PRIORITY_USER);
        g_object_unref(prov);
    }

    static gboolean onAllowDndToggle(GtkSwitch *widget, gboolean state, gpointer user_data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(user_data);
        std::thread([self, state]() { self->setAllowDndControl(state); }).detach();
        return FALSE;
    }

    static gboolean onAllowLockToggle(GtkSwitch *widget, gboolean state, gpointer user_data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(user_data);
        std::thread([self, state]() { self->setAllowLockControl(state); }).detach();
        return FALSE;
    }

    static gboolean onLockOnDisconnectToggle(GtkSwitch *widget, gboolean state, gpointer user_data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(user_data);
        std::thread([self, state]() { self->setLockScreenOnDisconnect(state); }).detach();
        return FALSE;
    }

    static void onLockScreenButtonClicked(GtkButton *button, gpointer user_data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(user_data);
        std::cout << "Manual lock button pressed" << std::endl;
        std::thread([self]() { self->lockScreen(); }).detach();
    }

    void buildGUI() {
        gtk_init(nullptr, nullptr);

        GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
        gtk_window_set_title(GTK_WINDOW(window), "Mursync Desktop Server");
        gtk_window_set_default_size(GTK_WINDOW(window), 600, 400);
        g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), nullptr);

        GtkWidget *grid = gtk_grid_new();
        gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
        gtk_grid_set_column_spacing(GTK_GRID(grid), 10);
        gtk_container_set_border_width(GTK_CONTAINER(window), 20);
        gtk_container_add(GTK_CONTAINER(window), grid);

        GtkWidget *title = gtk_label_new(NULL);
        gtk_label_set_markup(GTK_LABEL(title), "<b><big>Mursync Server</big></b>");
        gtk_grid_attach(GTK_GRID(grid), title, 0, 0, 2, 1);

        status_label = gtk_label_new("○ DISCONNECTED");
        gtk_grid_attach(GTK_GRID(grid), status_label, 0, 1, 2, 1);

        device_info_label = gtk_label_new("No device connected");
        gtk_label_set_line_wrap(GTK_LABEL(device_info_label), true);
        gtk_grid_attach(GTK_GRID(grid), device_info_label, 0, 2, 2, 1);

        GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
        gtk_grid_attach(GTK_GRID(grid), sep, 0, 3, 2, 1);

        GtkWidget *frame = gtk_frame_new("Server Settings");
        gtk_grid_attach(GTK_GRID(grid), frame, 0, 4, 2, 1);
        GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
        gtk_container_add(GTK_CONTAINER(frame), vbox);

        GtkWidget *hbox1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        GtkWidget *label1 = gtk_label_new("Allow Phone DND Control:");
        allow_dnd_switch = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(allow_dnd_switch), getAllowDndControl());
        g_signal_connect(allow_dnd_switch, "state-set", G_CALLBACK(onAllowDndToggle), this);
        gtk_box_pack_start(GTK_BOX(hbox1), label1, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(hbox1), allow_dnd_switch, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(vbox), hbox1, FALSE, FALSE, 0);

        GtkWidget *hbox2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        GtkWidget *label2 = gtk_label_new("Allow Phone to Lock Screen:");
        allow_lock_switch = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(allow_lock_switch), getAllowLockControl());
        g_signal_connect(allow_lock_switch, "state-set", G_CALLBACK(onAllowLockToggle), this);
        gtk_box_pack_start(GTK_BOX(hbox2), label2, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(hbox2), allow_lock_switch, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(vbox), hbox2, FALSE, FALSE, 0);

        GtkWidget *hbox3 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        GtkWidget *label3 = gtk_label_new("Lock Screen on Disconnect:");
        lock_on_disconnect_switch = gtk_switch_new();
        gtk_switch_set_active(GTK_SWITCH(lock_on_disconnect_switch), getLockScreenOnDisconnect());
        g_signal_connect(lock_on_disconnect_switch, "state-set", G_CALLBACK(onLockOnDisconnectToggle), this);
        gtk_box_pack_start(GTK_BOX(hbox3), label3, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(hbox3), lock_on_disconnect_switch, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(vbox), hbox3, FALSE, FALSE, 0);

        GtkWidget *hbox4 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        lock_screen_button = gtk_button_new_with_label("Lock Screen Now");
        g_signal_connect(lock_screen_button, "clicked", G_CALLBACK(onLockScreenButtonClicked), this);
        gtk_box_pack_start(GTK_BOX(hbox4), lock_screen_button, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(vbox), hbox4, FALSE, FALSE, 0);

        gtk_widget_show_all(window);
    }

    void runGUI() {
        buildGUI();
        gtk_main();
    }

    void run() {
        if (!startServer()) {
            std::cerr << "Failed to start server" << std::endl;
            return;
        }
        runGUI();
    }
};

void run_server_gui() {
    std::cout << "Mursync Desktop Server v1.0" << std::endl;
    DesktopServerGUI server;
    server.run();
}
