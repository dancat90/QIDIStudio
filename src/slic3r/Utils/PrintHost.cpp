#include "PrintHost.hpp"

#include <vector>
#include <thread>
#include <exception>
#include <boost/optional.hpp>
#include <boost/filesystem.hpp>

#include <wx/string.h>
#include <wx/app.h>
#include <wx/arrstr.h>

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Channel.hpp"
#include "OctoPrint.hpp"
#include "Duet.hpp"
#include "FlashAir.hpp"
#include "AstroBox.hpp"
#include "Repetier.hpp"
#include "MKS.hpp"
#include "../GUI/PrintHostDialogs.hpp"
#include "libslic3r/Log.hpp"

namespace fs = boost::filesystem;
using boost::optional;
using Slic3r::GUI::PrintHostQueueDialog;

namespace Slic3r {


PrintHost::~PrintHost() {}

PrintHost* PrintHost::get_print_host(DynamicPrintConfig *config)
{
    PrinterTechnology tech = ptFFF;

    {
        const auto opt = config->option<ConfigOptionEnum<PrinterTechnology>>("printer_technology");
        if (opt != nullptr) {
            tech = opt->value;
        }
    }

    if (tech == ptFFF) {
        const auto opt = config->option<ConfigOptionEnum<PrintHostType>>("host_type");
        const auto host_type = opt != nullptr ? opt->value : htOctoPrint;

        switch (host_type) {
            case htOctoPrint: return new OctoPrint(config);
            case htDuet:      return new Duet(config);
            case htFlashAir:  return new FlashAir(config);
            case htAstroBox:  return new AstroBox(config);
            case htRepetier:  return new Repetier(config);
            case htPrusaLink: return new PrusaLink(config);
            case htMKS:       return new MKS(config);
            default:          return nullptr;
        }
    } else {
        return new SL1Host(config);
    }
}

//y
PrintHost *PrintHost::get_print_host_url(std::string url, std::string local_ip) { return new OctoPrint(url, local_ip); }

wxString PrintHost::format_error(const std::string &body, const std::string &error, unsigned status) const
{
    if (status != 0) {
        auto wxbody = wxString::FromUTF8(body.data());
        return wxString::Format("HTTP %u: %s", status, wxbody);
    } else {
        return wxString::FromUTF8(error.data());
    }
}


struct PrintHostJobQueue::priv
{
    // XXX: comment on how bg thread works

    PrintHostJobQueue *q;

    Channel<PrintHostJob> channel_jobs;
    Channel<size_t> channel_cancels;
    size_t job_id = 0;
    int prev_progress = -1;
    fs::path source_to_remove;

    std::thread bg_thread;
    bool bg_exit = false;

    PrintHostJobQueue::QueueDialogGetter get_queue_dialog;
    // Created by enqueue() before the upload thread is started. The worker only posts here.
    PrintHostQueueDialog *dialog = nullptr;

    priv(PrintHostJobQueue *q) : q(q) {}

    PrintHostQueueDialog *ensure_dialog()
    {
        if (!dialog && get_queue_dialog)
            dialog = get_queue_dialog();
        return dialog;
    }

    void emit_progress(int progress);
    //dk14
    void emit_error(wxString error, bool silent = false);
    void emit_cancel(size_t id);
    void start_bg_thread();
    void stop_bg_thread();
    void bg_thread_main();
    void progress_fn(Http::Progress progress, bool &cancel);
    void remove_source(const fs::path &path);
    void remove_source();
    void perform_job(PrintHostJob the_job);
    bool cancel_fn();
    void emit_waittime(int waittime, size_t id);
    //dk14
    void emit_pending_waittimes();
};

PrintHostJobQueue::PrintHostJobQueue(QueueDialogGetter get_queue_dialog)
    : p(new priv(this))
{
    p->get_queue_dialog = std::move(get_queue_dialog);
}

PrintHostJobQueue::~PrintHostJobQueue()
{
    if (p) { p->stop_bg_thread(); }
}

void PrintHostJobQueue::priv::emit_progress(int progress)
{
    if (!dialog)
        return;
    auto evt = new PrintHostQueueDialog::Event(GUI::EVT_PRINTHOST_PROGRESS, dialog->GetId(), job_id, progress);
    wxQueueEvent(dialog, evt);
}

//dk14
void PrintHostJobQueue::priv::emit_error(wxString error, bool silent)
{
    if (!dialog)
        return;
    auto evt = new PrintHostQueueDialog::Event(GUI::EVT_PRINTHOST_ERROR, dialog->GetId(), job_id, std::move(error));
    evt->silent = silent;
    wxQueueEvent(dialog, evt);
}

void PrintHostJobQueue::priv::emit_cancel(size_t id)
{
    if (!dialog)
        return;
    auto evt = new PrintHostQueueDialog::Event(GUI::EVT_PRINTHOST_CANCEL, dialog->GetId(), id);
    wxQueueEvent(dialog, evt);
}

void PrintHostJobQueue::priv::start_bg_thread()
{
    if (bg_thread.joinable()) { return; }

    std::shared_ptr<priv> p2 = q->p;
    bg_thread = std::thread([p2]() {
        p2->bg_thread_main();
    });
}

void PrintHostJobQueue::priv::stop_bg_thread()
{
    if (bg_thread.joinable()) {
        bg_exit = true;
        channel_jobs.push(PrintHostJob()); // Push an empty job to wake up bg_thread in case it's sleeping
        bg_thread.detach();                // Let the background thread go, it should exit on its own
    }
}

// 10
void PrintHostJobQueue::priv::emit_waittime(int waittime, size_t id)
{
    auto evt = new PrintHostQueueDialog::Event(GUI::EVT_PRINTHOST_WAIT, dialog->GetId(), id, waittime, 0);
    wxQueueEvent(dialog, evt);
}

//dk14
void PrintHostJobQueue::priv::emit_pending_waittimes()
{
    const auto now = std::chrono::system_clock::now();
    auto jobs = channel_jobs.lock_read();
    size_t id = job_id + 1;
    for (const auto& job : *jobs) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - job.create_time).count();
        const auto remaining = job.sendinginterval - elapsed;
        emit_waittime(remaining > 0 ? static_cast<int>(remaining) : 0, id++);
    }
}

void PrintHostJobQueue::priv::bg_thread_main()
{
    // bg thread entry point

    try {
        // Pick up jobs from the job channel:
        while (! bg_exit) {
            auto job = channel_jobs.pop();   // Sleeps in a cond var if there are no jobs
            if (job.empty()) {
                // This happens when the thread is being stopped
                break;
            }

            source_to_remove = job.upload_data.source_path;

            if (! job.cancelled) {
                perform_job(std::move(job));
            }

            job_id++;
            if (channel_jobs.size_hint() == 0) {
                //y79
                remove_source();
                GUI::wxGetApp().plater()->resetUploadCount();
            }
        }
    } catch (const std::exception &e) {
        emit_error(e.what());
    }

    // Cleanup leftover files, if any
    remove_source();
    auto jobs = channel_jobs.lock_rw();
    for (const PrintHostJob &job : *jobs) {
        remove_source(job.upload_data.source_path);
    }
}

void PrintHostJobQueue::priv::progress_fn(Http::Progress progress, bool &cancel)
{
    if (cancel) {
        // When cancel is true from the start, Http indicates request has been cancelled
        emit_cancel(job_id);
        return;
    }

    if (bg_exit) {
        cancel = true;
        return;
    }

    if (channel_cancels.size_hint() > 0) {
        // Lock both queues
        auto cancels = channel_cancels.lock_rw();
        auto jobs = channel_jobs.lock_rw();

        for (size_t cancel_id : *cancels) {
            if (cancel_id == job_id) {
                cancel = true;
            } else if (cancel_id > job_id) {
                const size_t idx = cancel_id - job_id - 1;
                if (idx < jobs->size()) {
                    jobs->at(idx).cancelled = true;
                    BOOST_LOG_TRIVIAL(debug) << boost::format("PrintHostJobQueue: Job id %1% cancelled") % cancel_id;
                    emit_cancel(cancel_id);
                }
            }
        }

        cancels->clear();
    }

    if (! cancel) {
        int gui_progress = progress.ultotal > 0 ? 100*progress.ulnow / progress.ultotal : 0;
        if (gui_progress != prev_progress) {
            emit_progress(gui_progress);
            prev_progress = gui_progress;
        }
    }
    emit_pending_waittimes();//dk14
}

void PrintHostJobQueue::priv::remove_source(const fs::path &path)
{
    if (! path.empty()) {
        boost::system::error_code ec;
        fs::remove(path, ec);
        if (ec) {
            BOOST_LOG_TRIVIAL(error) << boost::format("PrintHostJobQueue: Error removing file `%1%`: %2%") % path % ec;
        }
    }
}

void PrintHostJobQueue::priv::remove_source()
{
    remove_source(source_to_remove);
    source_to_remove.clear();
}

bool PrintHostJobQueue::priv::cancel_fn()
{
    bool cancel = false;
    if (channel_cancels.size_hint() > 0) {
        // Lock both queues
        auto cancels = channel_cancels.lock_rw();
        auto jobs    = channel_jobs.lock_rw();

        for (size_t cancel_id : *cancels) {
            if (cancel_id == job_id) {
                cancel = true;
            } else if (cancel_id > job_id) {
                const size_t idx = cancel_id - job_id - 1;
                if (idx < jobs->size()) {
                    jobs->at(idx).cancelled = true;
                    BOOST_LOG_TRIVIAL(error) << boost::format("PrintHostJobQueue: Job id %1% cancelled") % cancel_id;
                    emit_cancel(cancel_id);
                }
            }
        }
        if (!cancel) {
            cancels->clear();
    }
}
return cancel;
}

void PrintHostJobQueue::priv::perform_job(PrintHostJob the_job)
{
    while(true){
    std::chrono::system_clock::time_point curr_time = std::chrono::system_clock::now();
    auto                                  diff      = std::chrono::duration_cast<std::chrono::milliseconds>(curr_time - the_job.create_time);

    emit_waittime((the_job.sendinginterval - (diff.count() / 1000)) > 0 ? (the_job.sendinginterval - (diff.count() / 1000)) : 0, job_id);

    emit_pending_waittimes();//dk14
    

    if (diff.count() > (the_job.sendinginterval)* 1000) {
        BOOST_LOG_TRIVIAL(debug) << "task_manager: diff count = " << diff.count() << " milliseconds";
        break;
    }
    if (this->cancel_fn())
        break;
    boost::this_thread::sleep(boost::posix_time::seconds(1));
    }

    if (this->cancel_fn())
    {
        emit_cancel(this->job_id);
    }
    else
    {
        emit_progress(0);   // Indicate the upload is starting

        //dk14 With custom upload channel, keep queue flow; per-device errors go to batch aggregation.
        const bool silent_error = static_cast<bool>(the_job.upload_override);
        PrintHost::ProgressFn progress_cb = [this](Http::Progress progress, bool &cancel) { this->progress_fn(std::move(progress), cancel); };
        PrintHost::ErrorFn    error_cb    = [this, silent_error](wxString error) {
            emit_error(std::move(error), silent_error);
        };

        //dk14 Multi-device tasks use HTTP/P2P callbacks; normal tasks keep original upload API.
        bool success = the_job.upload_override
            ? the_job.upload_override(*the_job.printhost, std::move(the_job.upload_data), progress_cb, error_cb)
            : the_job.printhost->upload(std::move(the_job.upload_data), progress_cb, error_cb);

        if (success) {
            emit_progress(100);
        }
    }
}

void PrintHostJobQueue::enqueue(PrintHostJob job)
{
    // Create the dialog before the upload thread runs. The worker only posts to it.
    if (PrintHostQueueDialog *dlg = p->ensure_dialog())
        dlg->append_job(job);
    p->start_bg_thread();
    p->channel_jobs.push(std::move(job));
}



void PrintHostJobQueue::cancel(size_t id)
{
    p->channel_cancels.push(id);
}

}
