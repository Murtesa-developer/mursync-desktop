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

// ============================================================================
class SimpleJsonConfig {
public:
    struct Settings {
        bool allow_dnd_control = true;
        bool allow_lock_control = true;
        bool lock_screen_on_disconnect = false;
        int server_port = 8022;
        std::string auth_token;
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

        auto find_string = [&](const std::string& key, std::string& out) {
            size_t pos = content.find("\"" + key + "\"");
            if (pos != std::string::npos) {
                size_t colon = content.find(':', pos);
                size_t val_start = content.find_first_not_of(" \t\n\r", colon + 1);
                if (val_start != std::string::npos && content[val_start] == '"') {
                    size_t end_quote = content.find('"', val_start + 1);
                    if (end_quote != std::string::npos)
                        out = content.substr(val_start + 1, end_quote - val_start - 1);
                }
            }
        };

        find_bool("allow_dnd_control", settings.allow_dnd_control);
        find_bool("allow_lock_control", settings.allow_lock_control);
        find_bool("lock_screen_on_disconnect", settings.lock_screen_on_disconnect);
        find_int("server_port", settings.server_port);
        find_string("auth_token", settings.auth_token);
        return true;
    }

    static bool save(const std::string& filename, const Settings& settings) {
        std::ofstream file(filename);
        if (!file.is_open()) return false;

        file << "{\n"
             << "  \"allow_dnd_control\": " << (settings.allow_dnd_control ? "true" : "false") << ",\n"
             << "  \"allow_lock_control\": " << (settings.allow_lock_control ? "true" : "false") << ",\n"
             << "  \"lock_screen_on_disconnect\": " << (settings.lock_screen_on_disconnect ? "true" : "false") << ",\n"
             << "  \"server_port\": " << settings.server_port << ",\n"
             << "  \"auth_token\": \"" << settings.auth_token << "\"\n"
             << "}\n";
        return true;
    }
};

// ============================================================================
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

// ============================================================================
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

    // FIX: use recursive mutex to avoid deadlock
    std::recursive_mutex settings_mutex;

    std::string config_file = "mursync_config.json";

    std::string auth_token;
    bool screen_locked;
    std::mutex lock_mutex;

    GtkWidget *status_label;
    GtkWidget *device_info_label;
    GtkWidget *token_label;
    GtkWidget *allow_dnd_switch;
    GtkWidget *allow_lock_switch;
    GtkWidget *lock_on_disconnect_switch;
    GtkWidget *lock_screen_button;
    GtkWidget *reset_token_button;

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
        if (server_fd >= 0) {
            shutdown(server_fd, SHUT_RDWR);
            close(server_fd);
        }
        {
            std::lock_guard<std::mutex> lock(clients_mutex);
            for (auto& p : clients) {
                p.second->alive = false;
                shutdown(p.first, SHUT_RDWR);
                close(p.first);
                delete p.second;
            }
            clients.clear();
        }
        if (accept_thread.joinable()) accept_thread.join();
        if (heartbeat_thread.joinable()) heartbeat_thread.join();
        if (update_ui_source_id > 0) g_source_remove(update_ui_source_id);
    }

    void loadConfig() {
        SimpleJsonConfig::Settings s;
        if (SimpleJsonConfig::load(config_file, s)) {
            std::lock_guard<std::recursive_mutex> lock(settings_mutex);
            allow_dnd_control = s.allow_dnd_control;
            allow_lock_control = s.allow_lock_control;
            lock_screen_on_disconnect = s.lock_screen_on_disconnect;
            server_port = s.server_port;
            auth_token = s.auth_token;
        }
        std::cout << "Loaded config. Token: " << (auth_token.empty() ? "None" : auth_token) << std::endl;
    }

    void saveConfig() {
        SimpleJsonConfig::Settings s;
        {
            std::lock_guard<std::recursive_mutex> lock(settings_mutex);
            s.allow_dnd_control = allow_dnd_control;
            s.allow_lock_control = allow_lock_control;
            s.lock_screen_on_disconnect = lock_screen_on_disconnect;
            s.server_port = server_port;
            s.auth_token = auth_token;
        }
        SimpleJsonConfig::save(config_file, s);
    }

    bool getAllowDndControl() {
        std::lock_guard<std::recursive_mutex> lock(settings_mutex);
        return allow_dnd_control;
    }
    void setAllowDndControl(bool v) {
        {
            std::lock_guard<std::recursive_mutex> lock(settings_mutex);
            allow_dnd_control = v;
        }
        saveConfig();
    }

    bool getAllowLockControl() {
        std::lock_guard<std::recursive_mutex> lock(settings_mutex);
        return allow_lock_control;
    }
    void setAllowLockControl(bool v) {
        {
            std::lock_guard<std::recursive_mutex> lock(settings_mutex);
            allow_lock_control = v;
        }
        saveConfig();
    }

    bool getLockScreenOnDisconnect() {
        std::lock_guard<std::recursive_mutex> lock(settings_mutex);
        return lock_screen_on_disconnect;
    }
    void setLockScreenOnDisconnect(bool v) {
        {
            std::lock_guard<std::recursive_mutex> lock(settings_mutex);
            lock_screen_on_disconnect = v;
        }
        saveConfig();
    }

    std::string getAuthToken() {
        std::lock_guard<std::recursive_mutex> lock(settings_mutex);
        return auth_token;
    }

    void resetToken() {
        {
            std::lock_guard<std::recursive_mutex> lock(settings_mutex);
            auth_token.clear();
        }
        saveConfig();
        std::cout << "Token cleared." << std::endl;
        g_idle_add((GSourceFunc)refreshTokenDisplayIdle, this);
    }

    bool validateToken(const std::string& incoming) {
        std::lock_guard<std::recursive_mutex> lock(settings_mutex);
        if (auth_token.empty()) {
            auth_token = incoming;
            saveConfig();  // recursive lock, safe now
            std::cout << "Token paired: " << auth_token << std::endl;
            return true;
        }
        return incoming == auth_token;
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
        system(full.c_str());
    }

    void lockScreen() {
        if (isScreenLocked()) return;
        {
            std::lock_guard<std::mutex> lock(lock_mutex);
            if (screen_locked) return;
            screen_locked = true;
        }
        system("loginctl lock-session 2>/dev/null || "
               "gnome-screensaver-command -l 2>/dev/null || "
               "xdg-screensaver lock 2>/dev/null || "
               "dm-tool lock 2>/dev/null");
    }

    bool startServer() {
        server_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (server_fd < 0) {
            std::cerr << "Failed to create socket" << std::endl;
            return false;
        }

        int opt = 1;
        setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        struct sockaddr_in addr;
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons(server_port);

        if (bind(server_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            std::cerr << "Failed to bind" << std::endl;
            return false;
        }
        if (listen(server_fd, 10) < 0) {
            std::cerr << "Failed to listen" << std::endl;
            return false;
        }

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
            int ret = poll(fds, 1, 500);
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
                    g_idle_add((GSourceFunc)updateUIIdle, this);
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
            int ret = poll(fds, 1, 500);
            if (ret > 0 && (fds[0].revents & POLLIN)) {
                memset(buffer, 0, sizeof(buffer));
                int n = read(client_fd, buffer, sizeof(buffer)-1);
                if (n <= 0) {
                    std::cout << "Client disconnected" << std::endl;
                    removeClient(client_fd);
                    break;
                }
                partial += std::string(buffer, n);
                size_t pos;
                while ((pos = partial.find('\n')) != std::string::npos) {
                    std::string msg = partial.substr(0, pos);
                    partial = partial.substr(pos+1);
                    if (!msg.empty()) {
                        std::cout << "Processing: " << msg << std::endl;
                        processMessage(client_fd, msg);
                    }
                }
            } else if (ret < 0) {
                break;
            }
        }
    }

    void processMessage(int client_fd, const std::string& msg) {
        std::vector<std::string> parts = split(msg, '|');
        if (parts.empty()) return;

        ClientSession* session = nullptr;
        {
            std::lock_guard<std::mutex> lock(clients_mutex);
            auto it = clients.find(client_fd);
            if (it == clients.end()) return;
            session = it->second;
        }

        if (parts[0] == "HANDSHAKE" && parts.size() >= 3) {
            std::string client_token = parts[2];
            std::cout << "Handshake token: " << client_token << std::endl;

            if (!validateToken(client_token)) {
                std::string err = "ERROR:Invalid token\n";
                send(client_fd, err.c_str(), err.size(), MSG_NOSIGNAL);
                std::cout << "Rejected: token mismatch" << std::endl;
                removeClient(client_fd);
                return;
            }

            session->desktop_env = parts[1];
            session->token = client_token;
            session->authenticated = true;
            session->updateHeartbeat();
            
            const char* ack = "ACK\n";
            int sent = send(client_fd, ack, 4, MSG_NOSIGNAL);
            std::cout << "Sent ACK (" << sent << " bytes)" << std::endl;
            
            {
                std::lock_guard<std::mutex> lk(lock_mutex);
                screen_locked = false;
            }
            g_idle_add((GSourceFunc)updateUIIdle, this);
        }
        else if (parts[0] == "PING" && session->authenticated) {
            session->updateHeartbeat();
            int dnd_state = getDesktopDNDState() ? 1 : 0;
            int lock_state = isScreenLocked() ? 1 : 0;
            std::string response = "PONG|" + std::to_string(dnd_state) + "|" + std::to_string(lock_state) + "\n";
            send(client_fd, response.c_str(), response.length(), MSG_NOSIGNAL);
        }
        else if (parts[0] == "DND" && parts.size() >= 2 && session->authenticated) {
            if (!getAllowDndControl()) {
                send(client_fd, "ERROR: Not allowed\n", 19, MSG_NOSIGNAL);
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
                return;
            }
            std::thread([this]() { lockScreen(); }).detach();
            send(client_fd, "LOCK_ACK\n", 9, MSG_NOSIGNAL);
        }
    }

    void checkHeartbeats() {
        while (running) {
            std::this_thread::sleep_for(std::chrono::seconds(10));
            std::lock_guard<std::mutex> lock(clients_mutex);
            auto it = clients.begin();
            while (it != clients.end()) {
                if (it->second->isHeartbeatExpired()) {
                    std::cout << "Heartbeat timeout" << std::endl;
                    int fd = it->first;
                    it->second->alive = false;
                    close(fd);
                    delete it->second;
                    clients.erase(it++);
                    g_idle_add((GSourceFunc)updateUIIdle, this);
                } else {
                    ++it;
                }
            }
        }
    }

    void removeClient(int client_fd) {
        {
            std::lock_guard<std::mutex> lock(clients_mutex);
            auto it = clients.find(client_fd);
            if (it == clients.end()) return;
            it->second->alive = false;
            close(client_fd);
            delete it->second;
            clients.erase(it);
        }
        g_idle_add((GSourceFunc)updateUIIdle, this);
    }

    std::vector<std::string> split(const std::string& s, char delim) {
        std::vector<std::string> tokens;
        std::string token;
        std::istringstream ss(s);
        while (std::getline(ss, token, delim))
            tokens.push_back(token);
        return tokens;
    }

    // -------------------------------------------------------------------------
    // GUI idle callbacks (safe to call from any thread)
    // -------------------------------------------------------------------------
    static gboolean updateUIIdle(gpointer data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(data);
        self->refreshDeviceInfo();
        self->refreshConnectionStatus();
        self->refreshTokenDisplay();
        return G_SOURCE_REMOVE;
    }

    static gboolean refreshTokenDisplayIdle(gpointer data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(data);
        self->refreshTokenDisplay();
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
    }

    void refreshTokenDisplay() {
        std::string tok = getAuthToken();
        std::string text = tok.empty() ? "No token (open for pairing)" : "Token: " + tok;
        gtk_label_set_text(GTK_LABEL(token_label), text.c_str());
    }

    // -------------------------------------------------------------------------
    // GUI signal handlers
    // -------------------------------------------------------------------------
    static gboolean onAllowDndToggle(GtkSwitch *widget, gboolean state, gpointer user_data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(user_data);
        self->setAllowDndControl(state);
        return FALSE;
    }

    static gboolean onAllowLockToggle(GtkSwitch *widget, gboolean state, gpointer user_data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(user_data);
        self->setAllowLockControl(state);
        return FALSE;
    }

    static gboolean onLockOnDisconnectToggle(GtkSwitch *widget, gboolean state, gpointer user_data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(user_data);
        self->setLockScreenOnDisconnect(state);
        return FALSE;
    }

    static void onLockScreenButtonClicked(GtkButton *button, gpointer user_data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(user_data);
        std::thread([self]() { self->lockScreen(); }).detach();
    }

    static void onResetTokenClicked(GtkButton *button, gpointer user_data) {
        DesktopServerGUI* self = static_cast<DesktopServerGUI*>(user_data);
        self->resetToken();
    }

    // -------------------------------------------------------------------------
    // Build & run the GUI
    // -------------------------------------------------------------------------
    void buildGUI() {
        // gtk_init() must already have been called (see run() below)
        GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
        gtk_window_set_title(GTK_WINDOW(window), "Mursync Desktop Server");
        gtk_window_set_default_size(GTK_WINDOW(window), 600, 500);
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

        GtkWidget *token_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        token_label = gtk_label_new("No token");
        reset_token_button = gtk_button_new_with_label("Reset Token");
        g_signal_connect(reset_token_button, "clicked", G_CALLBACK(onResetTokenClicked), this);
        gtk_box_pack_start(GTK_BOX(token_box), token_label, TRUE, TRUE, 0);
        gtk_box_pack_end(GTK_BOX(token_box), reset_token_button, FALSE, FALSE, 0);
        gtk_grid_attach(GTK_GRID(grid), token_box, 0, 3, 2, 1);

        GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
        gtk_grid_attach(GTK_GRID(grid), sep, 0, 4, 2, 1);

        GtkWidget *frame = gtk_frame_new("Server Settings");
        gtk_grid_attach(GTK_GRID(grid), frame, 0, 5, 2, 1);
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
        gtk_init(nullptr, nullptr);   // only once

        if (!startServer()) {
            std::cerr << "Failed to start server" << std::endl;
            return;
        }
        runGUI();
    }
};

// ---------------------------------------------------------------------------
// Public entry point used by main.cpp
// ---------------------------------------------------------------------------
void run_server_gui() {
    std::cout << "Mursync Desktop Server v1.0" << std::endl;
    DesktopServerGUI server;
    server.run();
}