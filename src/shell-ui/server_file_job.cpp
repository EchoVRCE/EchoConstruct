#include <ui/server_file_job.hpp>

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <utility>
#include <vector>

#include <echo/foundation/id_name.hpp>
#include <echo/foundation/worker_pool.hpp>
#include <ui/app_jobs.hpp>

namespace echo::ui {
namespace fs = std::filesystem;
namespace {

struct Making {
    fs::path                       path;
    std::shared_ptr<ServerFileJob> job;
};

// Never destroyed: a job can end during the program's exit.
struct AllMaking {
    std::mutex              mutex;
    std::condition_variable ended;
    std::vector<Making>     jobs;   // oldest first
};
AllMaking& all_making() {
    static AllMaking* const all = new AllMaking;
    return *all;
}

}  // namespace

std::shared_ptr<ServerFileJob> start_server_file(ServerFileRequest request, fs::path folder) {
    const std::shared_ptr<ServerFileJob> job(new ServerFileJob(request.levels.front().name));
    const fs::path                       path = std::max(folder, request.other_folder) / request.levels.front().name;   // the same for both places
    AllMaking&                           all = all_making();
    {
        const std::lock_guard lock(all.mutex);
        for (const Making& other : all.jobs)
            if (other.path == path) other.job->cancel();
        all.jobs.push_back({path, job});
    }
    app_detach([job, path, request = std::move(request), folder = std::move(folder), names = foundation::ScopedIdNamer::current()]() mutable {
        const BelowNormalPriority in_background;
        AllMaking&                all = all_making();
        {
            std::unique_lock lock(all.mutex);
            all.ended.wait(lock, [&] { return std::ranges::find(all.jobs, path, &Making::path)->job == job; });
        }
        {
            const foundation::ScopedIdNamer naming(std::move(names));
            job->file_ = write_server_file(request, folder, job->cancel_, &job->share_);
        }
        job->done_ = true;
        const std::lock_guard lock(all.mutex);
        std::erase_if(all.jobs, [&](const Making& m) { return m.job == job; });
        all.ended.notify_all();
    });
    return job;
}

std::string finish_server_files(std::chrono::milliseconds patience) {
    AllMaking&       all = all_making();
    std::unique_lock lock(all.mutex);
    const auto       none_left = [&] { return all.jobs.empty(); };
    if (all.ended.wait_for(lock, patience, none_left)) return {};
    std::string                                 maps;
    std::vector<std::shared_ptr<ServerFileJob>> stopped;
    for (const Making& m : all.jobs) {
        m.job->cancel();
        stopped.push_back(m.job);
    }
    all.ended.wait(lock, none_left);
    for (const std::shared_ptr<ServerFileJob>& job : stopped)
        if (job->file()->path.empty()) maps += (maps.empty() ? "" : ", ") + job->map;
    return maps;
}

}  // namespace echo::ui
