#include <fstream>
#include <filesystem>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <dirent.h>
#include <cstring>

#include "../../base_class.h"

class Root: public BaseClass {
public:
    Root();
    std::string doGet(Request *request, Response *response, const std::string &cur_path) override;
};

extern "C" BaseClass* createClass() {
    return new Root();
}

extern "C" void deleteClass(BaseClass* base) {
    delete base;
}

Root::Root() {}

std::string Root::doGet(Request *request, Response *response, const std::string &cur_path) {
    const std::string &full = request->getUrl();
    if (full.find("..") != std::string::npos || full.compare(0, 5, "/root") != 0) {
        response->sendError(403, "非法请求");
        return {};
    }
    std::string url = full.substr(5); // /root
    if (url.length() == 0 || url.find_first_not_of('/') == std::string::npos) {
        return "resources/index.html";
    }
    if (url[0] == '/') {
        return "resources" + url;
    }
    return "resources/" + url;
}
