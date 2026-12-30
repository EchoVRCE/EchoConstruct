#include "ui_test_hooks.hpp"

#ifdef IMGUI_ENABLE_TEST_ENGINE

#include <cstring>

namespace echo::shell::ui_test {
namespace {

struct Request {
    char id[128];
    int  age;
};

Request g_requests[kMaxRequests];
int     g_pending = 0;
bool    g_last_accepted = true;
char    g_unconsumed[128];

void request(const char* id) {
    g_last_accepted = g_pending < kMaxRequests && id != nullptr && std::strlen(id) < sizeof g_requests[0].id;
    if (!g_last_accepted) return;
    Request& r = g_requests[g_pending++];
    std::memcpy(r.id, id, std::strlen(id) + 1);
    r.age = 0;
}

void remove_at(int index) {
    g_requests[index] = g_requests[--g_pending];
}

}  // namespace

void open_modal_for_test(const char* title) { request(title); }
void open_popup_for_test(const char* id) { request(id); }

bool take_open_request(const char* id) {
    if (g_pending == 0) return false;
    for (int i = 0; i < g_pending; ++i)
        if (std::strcmp(g_requests[i].id, id) == 0) {
            remove_at(i);
            return true;
        }
    return false;
}

void end_frame() {
    for (int i = 0; i < g_pending; ++i) ++g_requests[i].age;
}

const char* take_unconsumed() {
    for (int i = 0; i < g_pending; ++i)
        if (g_requests[i].age >= kRequestFrames) {
            std::memcpy(g_unconsumed, g_requests[i].id, sizeof g_unconsumed);

            remove_at(i);
            return g_unconsumed;
        }
    return nullptr;
}

bool last_request_accepted() { return g_last_accepted; }

}  // namespace echo::shell::ui_test

#endif
