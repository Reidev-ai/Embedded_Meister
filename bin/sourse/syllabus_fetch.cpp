#include <libxml/HTMLparser.h>
#include <libxml/xpath.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace fs = std::filesystem;
using json = nlohmann::ordered_json;
using namespace std::chrono_literals;

const std::string site = "https://syllabus.kosen-k.go.jp";
struct Department { const char *site_id, *code, *name; };
constexpr Department departments[] = {
    {"11", "M", "機械工学科"}, {"12", "E", "電気工学科"},
    {"13", "D", "電子工学科"}, {"14", "J", "情報工学科"},
    {"15", "C", "物質工学科"},
};

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot read " + path.string());
    std::ostringstream data;
    data << in.rdbuf();
    return data.str();
}

void write_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    auto temp = path;
    temp += ".tmp-" + std::to_string(getpid());
    std::ofstream out(temp, std::ios::binary);
    out << content;
    out.close();
    if (!out) throw std::runtime_error("Cannot write " + temp.string());
    fs::rename(temp, path);
}

bool digits(const std::string& input) {
    return !input.empty() && input.find_first_not_of("0123456789") == std::string::npos;
}

std::map<std::string, std::string> query(const std::string& url) {
    std::map<std::string, std::string> result;
    auto at = url.find('?');
    if (at == std::string::npos) return result;
    std::istringstream fields(url.substr(at + 1));
    for (std::string field; std::getline(fields, field, '&');) {
        auto eq = field.find('=');
        if (eq != std::string::npos) result.emplace(field.substr(0, eq), field.substr(eq + 1));
    }
    return result;
}

std::string quote(const std::string& value) {
    std::string result = "'";
    for (char ch : value) result += ch == '\'' ? "'\\''" : std::string(1, ch);
    return result + "'";
}

class Client {
    fs::path cache;
    bool offline;
    std::chrono::steady_clock::time_point last;
public:
    Client(fs::path path, bool only_cache) : cache(std::move(path)), offline(only_cache) {}

    std::string get(const std::string& key, const std::string& url) {
        auto path = cache / (key + ".html");
        if (fs::exists(path) || offline) return read_file(path);
        for (int attempt = 0; attempt < 3; ++attempt) {
            std::this_thread::sleep_until(last + 5s);
            last = std::chrono::steady_clock::now();
            auto cmd = "curl --silent --show-error --proto '=https' --max-time 30 "
                       "--user-agent 'EmbeddedMeisterSyllabus/1.0' --write-out '\\n%{http_code}' " + quote(url);
            FILE* pipe = popen(cmd.c_str(), "r");
            if (!pipe) throw std::runtime_error("Cannot run curl");
            std::string body;
            std::array<char, 8192> buffer{};
            for (size_t n; (n = fread(buffer.data(), 1, buffer.size(), pipe));)
                body.append(buffer.data(), n);
            int status = pclose(pipe);
            auto delimiter = body.rfind('\n');
            auto http = delimiter == std::string::npos ? "" : body.substr(delimiter + 1);
            if (http == "403" || http == "429")
                throw std::runtime_error("HTTP " + http + ": access restricted; stopping");
            if (status == 0 && http == "200" && delimiter > 0) {
                body.resize(delimiter);
                write_file(path, body);
                return body;
            }
            if (status == 0 && (http.empty() || http.front() != '5'))
                throw std::runtime_error("HTTP " + http + ": " + url);
        }
        throw std::runtime_error("Request failed: " + url);
    }
};

struct XmlStringFree { void operator()(xmlChar* value) const { xmlFree(value); } };
using XmlString = std::unique_ptr<xmlChar, XmlStringFree>;

class Html {
    std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc;
public:
    explicit Html(const std::string& bytes) :
        doc(htmlReadMemory(bytes.data(), static_cast<int>(bytes.size()), nullptr, "UTF-8",
                           HTML_PARSE_NONET | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING), xmlFreeDoc) {
        if (!doc) throw std::runtime_error("Invalid HTML");
    }
    std::vector<xmlNode*> find(const char* expr, xmlNode* root = nullptr) const {
        std::unique_ptr<xmlXPathContext, decltype(&xmlXPathFreeContext)>
            ctx(xmlXPathNewContext(doc.get()), xmlXPathFreeContext);
        if (!ctx) throw std::runtime_error("Cannot create XPath context");
        ctx->node = root;
        std::unique_ptr<xmlXPathObject, decltype(&xmlXPathFreeObject)>
            result(xmlXPathEvalExpression(BAD_CAST expr, ctx.get()), xmlXPathFreeObject);
        if (!result) throw std::runtime_error(std::string("Invalid XPath: ") + expr);
        std::vector<xmlNode*> nodes;
        if (auto* set = result->nodesetval)
            for (int i = 0; i < set->nodeNr; ++i) nodes.push_back(set->nodeTab[i]);
        return nodes;
    }
};

bool tag(xmlNode* node, const char* name) {
    return node && node->type == XML_ELEMENT_NODE && xmlStrEqual(node->name, BAD_CAST name);
}

std::string property(xmlNode* node, const char* name) {
    XmlString value(xmlGetProp(node, BAD_CAST name));
    return value ? reinterpret_cast<const char*>(value.get()) : "";
}

void append_text(xmlNode* node, std::string& out) {
    if (node->type == XML_TEXT_NODE || node->type == XML_CDATA_SECTION_NODE) {
        if (!node->content) return;
        auto* raw = reinterpret_cast<const char*>(node->content);
        const std::string text = raw;
        auto first = text.find_first_not_of(" \n\r\t\f");
        if (first != std::string::npos) {
            if (!out.empty()) out += ' ';
            out += text.substr(first, text.find_last_not_of(" \n\r\t\f") - first + 1);
        }
    } else if (node->type == XML_ELEMENT_NODE && !tag(node, "script") && !tag(node, "style")) {
        for (auto* child = node->children; child; child = child->next) append_text(child, out);
    }
}

std::string content(xmlNode* node) {
    std::string out;
    append_text(node, out);
    return out;
}

json parse_course(const Html& html, const std::string& year) {
    auto tables = html.find("//table[contains(concat(' ',normalize-space(@class),' '),' table-bordered ')]");
    if (tables.empty()) throw std::runtime_error("Missing course information");
    json info = json::object(), sections = json::object(), tables_json = json::array();
    for (auto* row : html.find(".//tr", tables.front())) {
        for (auto* label : html.find("./th", row)) {
            auto cells = html.find("following-sibling::td[1]", label);
            if (!cells.empty()) info[content(label)] = content(cells.front());
        }
    }
    if (info.value("学校", "") != std::string("東京工業高等専門学校") ||
        info.value("開講年度", "").find("(" + year + "年度)") == std::string::npos)
        throw std::runtime_error("Unexpected school or opening year");
    for (auto* heading : html.find("//h3[contains(concat(' ',normalize-space(@class),' '),' bg-info ')]")) {
        std::string value;
        for (auto* node = heading->next; node && !tag(node, "h3"); node = node->next) {
            if (node->type != XML_ELEMENT_NODE) continue;
            auto part = content(node);
            if (part.empty()) continue;
            if (!value.empty()) value += "\n\n";
            value += part;
        }
        sections[content(heading)] = value;
    }
    for (auto* table : tables) {
        json rows = json::array();
        for (auto* row : html.find(".//tr", table)) {
            json cells = json::array();
            for (auto* cell : html.find("./th | ./td", row)) cells.push_back(content(cell));
            rows.push_back(std::move(cells));
        }
        tables_json.push_back(std::move(rows));
    }
    return {{"info", info}, {"sections", sections}, {"tables", tables_json}};
}

struct Course {
    std::string name, url, source_id, source_code, cache_key;
};

std::vector<Course> discoveries(const Html& html, const Department& dept, const std::string& year) {
    std::vector<Course> found;
    std::set<std::string> seen;
    for (auto* link : html.find("//div[starts-with(@id,'subject_')]/a[starts-with(@href,'/Pages/PublicSyllabus?')]")) {
        auto href = property(link, "href");
        auto q = query(href);
        auto id = property(link->parent, "id").substr(8);
        auto code = q["subject_code"];
        if (!digits(id) || q["school_id"] != "15" || q["department_id"] != dept.site_id ||
            !digits(q["year"]) || (code.empty() && q["subject_id"] != id))
            throw std::runtime_error("Unexpected course link: " + href);
        if (!seen.insert(href).second) continue;
        found.push_back({content(link), site + href, id, code,
                         "course-" + year + "-" + dept.code + "-" + id + "-" + q["year"]});
    }
    if (found.empty()) throw std::runtime_error(std::string("Missing course list: ") + dept.code);
    return found;
}

struct AssetLock {
    int fd;
    explicit AssetLock(const fs::path& path) : fd(open(path.c_str(), O_RDONLY | O_DIRECTORY)) {
        if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0) {
            if (fd >= 0) close(fd);
            throw std::runtime_error("Cannot lock assets directory");
        }
    }
    ~AssetLock() { close(fd); }
};

class SubjectIds {
    json map;
    std::map<std::string, size_t> by_name;
    std::map<std::string, std::set<unsigned long long>> ids_by_name;
    unsigned long long highest = 0;

public:
    explicit SubjectIds(json entries) : map(std::move(entries)) {
        if (!map.is_array()) throw std::runtime_error("Expected the name-based subject map");
        std::map<std::string, std::string> owners;
        for (size_t i = 0; i < map.size(); ++i) {
            auto name = map[i].at("name").get<std::string>();
            const auto& grades = map[i].at("ID");
            if (name.empty() || !by_name.emplace(name, i).second || !grades.is_object() || grades.empty())
                throw std::runtime_error("Invalid name or grade map in subject map");
            for (auto grade = grades.begin(); grade != grades.end(); ++grade) {
                if (grade.key().size() != 1 || grade.key()[0] < '1' ||
                    grade.key()[0] > '5' || !grade->is_array() || grade->empty())
                    throw std::runtime_error("Invalid grade or ID list for " + name);
                std::set<std::string> seen;
                for (const auto& entry : *grade) {
                    auto id = entry.get<std::string>();
                    if (!digits(id) || id.front() == '0' || !seen.insert(id).second)
                        throw std::runtime_error("Invalid or duplicate ID: " + id);
                    auto owner = owners.emplace(id, name).first;
                    if (owner->second != name)
                        throw std::runtime_error("ID assigned to multiple names: " + id);
                    auto number = std::stoull(id);
                    ids_by_name[name].insert(number);
                    highest = std::max(highest, number);
                }
            }
        }
    }

    bool contains(const std::string& name, const std::string& grade, const std::string& id) const {
        auto found = by_name.find(name);
        if (found == by_name.end()) return false;
        const auto& grades = map[found->second].at("ID");
        auto ids = grades.find(grade);
        return ids != grades.end() && std::find(ids->begin(), ids->end(), json(id)) != ids->end();
    }

    std::string allocate(const std::string& name, char grade, std::set<std::string>& reserved) {
        auto [found, added] = by_name.emplace(name, map.size());
        if (added) map.push_back({{"name", name}, {"ID", json::object()}});
        auto& candidates = ids_by_name[name];
        std::string id;
        for (auto candidate : candidates) {
            auto value = std::to_string(candidate);
            if (reserved.insert(grade + value).second) {
                id = std::move(value);
                break;
            }
        }
        if (id.empty()) {
            if (highest == std::numeric_limits<unsigned long long>::max())
                throw std::runtime_error("Subject ID range exhausted");
            candidates.insert(++highest);
            id = std::to_string(highest);
            reserved.insert(grade + id);
        }
        std::string grade_key(1, grade);
        if (!contains(name, grade_key, id)) {
            auto& ids = map[found->second]["ID"][grade_key];
            ids.push_back(id);
        }
        return id;
    }

    std::string serialized() const { return map.dump(2) + "\n"; }
};

struct ExistingCourse {
    std::string name, subject_id, file_id;
};

std::map<std::string, ExistingCourse> existing_courses(
    const fs::path& directory, const SubjectIds& registry, std::set<std::string>& reserved) {
    std::map<std::string, ExistingCourse> existing;
    if (!fs::exists(directory)) return existing;
    for (const auto& file : fs::directory_iterator(directory)) {
        if (!file.is_regular_file() || file.path().extension() != ".json") continue;
        auto key = file.path().stem().string();
        auto data = json::parse(read_file(file.path()));
        auto name = data.at("name").get<std::string>();
        auto id = data.at("subject_id").get<std::string>();
        auto grade = data.at("info").at("対象学年").get<std::string>();
        if (grade.size() != 1 || grade[0] < '1' || grade[0] > '5' || key != grade + id ||
            !registry.contains(name, grade, id))
            throw std::runtime_error("Existing file is inconsistent with the map: " + file.path().string());
        if (!existing.emplace(data.at("url").get<std::string>(), ExistingCourse{name, id, key}).second)
            throw std::runtime_error("Duplicate URL in " + directory.string());
        reserved.insert(key);
    }
    return existing;
}

int main(int argc, char** argv) try {
    if (argc < 4 || argc > 5 || (argc == 5 && std::string(argv[4]) != "--offline")) {
        std::cerr << "Usage: syllabus_fetch YEAR ASSETS CACHE [--offline]\n";
        return 2;
    }
    const std::string year = argv[1];
    if (year.size() != 4 || !digits(year)) throw std::runtime_error("YEAR must have four digits");
    const fs::path assets = argv[2];
    fs::create_directories(assets);
    AssetLock lock(assets);
    Client client(argv[3], argc == 5);
    const auto map_path = assets / "subject_map.json";
    SubjectIds registry(fs::exists(map_path) ? json::parse(read_file(map_path)) : json::array());
    std::vector<std::pair<fs::path, json>> output;
    for (const auto& dept : departments) {
        const auto directory = assets / "syllabus" / year / dept.code;
        std::set<std::string> reserved;
        auto existing = existing_courses(directory, registry, reserved);
        std::set<std::string> written;
        auto list_url = site + "/Pages/PublicSubjects?school_id=15&lang=ja&department_id=" +
                        dept.site_id + "&year=" + year;
        auto courses = discoveries(Html(client.get("list-" + year + "-" + dept.code, list_url)), dept, year);
        for (const auto& course : courses) {
            auto data = parse_course(Html(client.get(course.cache_key, course.url)), year);
            auto grade_text = data["info"].at("対象学年").get<std::string>();
            if (grade_text.size() != 1 || grade_text[0] < '1' || grade_text[0] > '5')
                throw std::runtime_error("Unexpected grade for " + course.url);
            auto match = existing.find(course.url);
            std::string subject_id;
            if (match != existing.end()) {
                if (match->second.name != course.name || match->second.file_id.front() != grade_text.front())
                    throw std::runtime_error("Name or grade changed; check ID for " + course.url);
                subject_id = match->second.subject_id;
            } else {
                subject_id = registry.allocate(course.name, grade_text.front(), reserved);
            }
            auto id = grade_text + subject_id;
            if (!written.insert(id).second) throw std::runtime_error("Duplicate course file: " + id);
            data["name"] = course.name;
            data["url"] = course.url;
            data["department_id"] = dept.site_id;
            data["department"] = dept.name;
            data["year"] = std::stoi(year);
            data["subject_id"] = subject_id;
            data["course_id"] = id;
            output.emplace_back(directory / (id + ".json"), std::move(data));
            std::cout << output.size() << ' ' << year << '-' << dept.code << '-' << id
                      << ' ' << course.name << std::endl;
        }
    }
    // Persist ID reservations first so an interrupted write can safely resume.
    write_file(map_path, registry.serialized());
    for (const auto& entry : output) write_file(entry.first, entry.second.dump(2) + "\n");
    std::cout << "Complete: " << output.size() << " courses.\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
