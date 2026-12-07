// g++ -std=c++17 -Wall -Wextra -pthread API.cpp -o api

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string_view>
#include <cinttypes>
#include "httplib.h"
#include <unistd.h>
#include <sys/wait.h>
#include <thread>
#include <chrono>
#include <time.h>

//型宣言
typedef uint16_t port_t;

#define STRINGIFY_IMPL(x) #x
#define STRINGIFY(x) STRINGIFY_IMPL(x)

#define DEFAULT_PORT 8080

// FILE PATH
#define Handbook "../assets/StudentHandbook.pdf"
#define Sub_map "../assets/subject_map.json"

// Error Code
#define FILE_NOT_FOUND 0x02

std::atomic<int8_t> cpu{-1};
void Server_status_check() {
    uint64_t total = 0, idle = 0, temp[8];

    while (1) {
        FILE *stat = fopen("/proc/stat", "r");

        if (stat != NULL) {
            int n = fscanf(stat,
                "cpu %" SCNu64 " %" SCNu64
                " %" SCNu64 " %" SCNu64
                " %" SCNu64 " %" SCNu64
                " %" SCNu64 " %" SCNu64,
                &temp[0], &temp[1],
                &temp[2], &temp[3],
                &temp[4], &temp[5],
                &temp[6], &temp[7]
            );

            fclose(stat);

            if (n == 8) {
                uint64_t now_total = 0;
                uint64_t now_idle = temp[3] + temp[4];

                for (int i = 0; i < 8; i++) {
                    now_total += temp[i];
                }

                if (total != 0 &&
                    now_total > total &&
                    now_idle >= idle) {

                    uint64_t diff_total = now_total - total;
                    uint64_t diff_idle = now_idle - idle;

                    if (diff_idle <= diff_total) {
                        cpu = (int8_t)(100.0 *
                            (1.0 - (double)diff_idle / diff_total));
                    }
                }

                total = now_total;
                idle = now_idle;
            }
        } else cpu = -1;

        std::this_thread::sleep_for(
            std::chrono::seconds(60)
        );
    }
}

void Log(const char *State, const char *Message) {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);

    char buf[32];

    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", t);

    static FILE *logFile = fopen("log.txt","w");
    if (!logFile) {
        _exit(EXIT_FAILURE);
    }
    fprintf(logFile, "[%s|%s] %s\n", State, buf, Message);
    printf(          "[%s|%s] %s\n", State, buf, Message);
}

class Config{
public:
    inline static port_t Port = DEFAULT_PORT;
    
    static void Read () {
        FILE *config = fopen("config.txt", "r");

        if (config == nullptr) {
            if (errno == ENOENT) {
                Create_And_Exit();
            } else {
                Log("ERRO", "No permission to open config.txt");
                _exit(EXIT_FAILURE);
            }
        }
        Get_Config(config);
        fclose(config);
        return;
    }

private:
    enum class Key { Port, Unknown };

    static Key toKey(std::string_view name) {
        if (name == "API_PORT") return Key::Port;

        return Key::Unknown;
    }

    static void Get_Config (FILE *config) {
        char line[256];
        char key_str[256];
        char data[256];
        while (fgets(line, sizeof(line), config)) {
            if (sscanf(line, "%255[^=]=%255s", key_str, data) != 2) continue;
            switch (toKey(key_str)) {
                case Key::Port:
                    if (sscanf(data, "%" SCNu16, &Port)) {
                        Log("INFO", "API_PORT set");
                    } else {
                        Log("INFO", "set API_PORT to " STRINGIFY(DEFAULT_PORT));
                    }
                    break;
                default:
                    Log("WARN", "Unknown config line");
                    break;
            }
        }
    }

    static void Create_And_Exit () {
        Log("ERRO", "Failed to open config.txt");
        FILE *config = fopen("config.txt", "w");
        fprintf(config, 
            "# API Configuration File\n"
            "API_PORT=\n"
        );
        fclose(config);
        exit(FILE_NOT_FOUND);
    }
};

class Handle {
public:
    inline static httplib::Server server;

    static void Setup () {
        Handle::server.Get("/help"  , Handle::Help);
        Handle::server.Get("/health", Handle::Health);
        Handle::server.Get("/status", Handle::Status);
        Handle::server.Get("/subject_map", Handle::Subject_map);
        Handle::server.Get("/search", Handle::Search);
        Handle::server.Get("/syllabus", Handle::syllabus);
        Handle::server.Get("/student_handbook", Handle::student_handbook);
    }

private:
    inline static std::atomic<int> search_queue{0};

    static void Help (const httplib::Request&, httplib::Response& res){
        res.set_content(
            "["
                R"({"command":"help","json_structure":null},)"
                R"({"command":"health","json_structure":null},)"
                R"({"command":"status","json_structure":null,"response":{"cpu":"100","search_queue":"5"}},)"
                R"({"command":"subject_map","json_structure":null},)"

                R"({"command":"search","json_structure":{"Key":["string1","string2"]}},)"

                R"({"command":"syllabus","json_structure":{"year":"","":"","id":""}},)"

                R"({"command":"student_handbook","json_structure":{"start_pdf_page":0,"end_pdf_page":0}})"
            "]",
            "application/json"
        );

        Log("INFO", "Called Help.");
    }

    static void Health (const httplib::Request&, httplib::Response& res){
        res.set_content(
            R"({"status":"ok"})",
            "application/json"
        );

        Log("INFO", "Called Health.");
    }

    static void Status (const httplib::Request&, httplib::Response& res){
        int8_t usage = cpu.load();

        char str[128];
        snprintf(str, sizeof(str),
            "{\"cpu\":\"%d\",\"search_queue\":\"%d\"}",
            usage, search_queue.load()
        );
        /* ex) {"cpu":"100","search_queue":"5"} */

        res.set_content(
            str,
            "application/json"
        );

        Log("INFO", "Called Status.");
    }

    static void Subject_map (const httplib::Request&, httplib::Response& res){
        if (!access(Sub_map, F_OK)) {
            res.set_file_content(
                Sub_map,
                "application/json"
            );
            Log("INFO", "Called Subject_map.");
            return;
        }

        res.status = 404;

        Log("ERRO", "subject_map.json not found");
        return;
    }

    static void Search (const httplib::Request&, httplib::Response& res){
        search_queue++;

        bool Found = false;
        if (Found) {
            res.set_content(
                R"({"result":null})",
                "application/json"
            );
        } else {
            res.status = 404;
            Log("INFO", "Search result not found");
        }

        search_queue--;
        return;
    }

    static void syllabus (const httplib::Request& req, httplib::Response& res){
        req["year"];
        req["id"];
        


        res.set_content(
            R"({"syllabus":null})",
            "application/json"
        );
        Log("INFO", "Called syllabus.");
    }

    static void student_handbook (const httplib::Request&, httplib::Response& res){
        Log("INFO", "Called student_handbook.");
        res.set_file_content(
            Handbook,
            "application/pdf"
        );
    }
};

class Setup {
public:
    static void setup () {
        pid_t map_pid = Subject_map();

        int status;
        if (waitpid(map_pid, &status, 0) == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            Log("ERRR", "Failed to create Subject_map");
            _exit(EXIT_FAILURE);
        }
    }

private:
    static pid_t Subject_map () {
        pid_t pid = fork();
        if (!pid){
            execl("./Create_Subject_Map", "Create_Subject_Map", static_cast<char*>(nullptr));
            Log("ERRO", "Failed to execute Create_Subject_Map");
            _exit(EXIT_FAILURE);
        } else if (pid > 0) {
            return pid;
        }

        Log("ERRO", "fork Error");
        _exit(1);
    }
};

int main () {
    Config::Read();

    //Setup::setup();

    std::thread(Server_status_check).detach();

    Handle::Setup();

    return Handle::server.listen("127.0.0.1", Config::Port) ? EXIT_SUCCESS : EXIT_FAILURE;
}