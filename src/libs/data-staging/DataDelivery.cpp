#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <algorithm>
#include <mutex>

#include "DataDeliveryComm.h"
#include "DataDelivery.h"

namespace DataStaging {

  Arc::Logger DataDelivery::logger(Arc::Logger::getRootLogger(), "DataStaging.DataDelivery");

  /// Delete DTR destination, called after losing contact with delivery process
  static void delete_dtr_destination(DTR_ptr dtr);

  // How a transfer moves through DataDelivery
  //
  // Each transfer is a delivery_t. It is in exactly one of these states,
  // which is determined by the list it is on and its starting and comm members:
  //
  //   QUEUED    on dtr_list, comm unset, starting false. Put there by
  //             receiveDTR(). The main loop moves it to STARTING as soon as
  //             one of the max_concurrent_starts start slots is free.
  //   STARTING  on dtr_list, starting true, holding a start slot. A
  //             start_delivery() thread is creating the Comm object, which is
  //             what starts the transfer. When the thread is done it sets
  //             comm, gives the slot back and the transfer is RUNNING.
  //   RUNNING   on dtr_list, comm set. The main loop polls comm on every pass
  //             until the transfer has exited or contact with it is lost.
  //   STOPPING  on finishing_list. A stop_delivery() thread releases the Comm
  //             object, removes the destination if needed and reports the DTR
  //             back to the Scheduler. reap_finished() deletes the object once
  //             that thread has returned.
  //
  // Other transitions:
  //   - Cancel: cancelDTR() only sets cancelled. The main loop moves a QUEUED
  //     or RUNNING transfer which has it set to STOPPING. A STARTING one is
  //     left until its start thread has finished and is cancelled then.
  //   - Start timeout: a transfer STARTING for longer than START_STOP_TIMEOUT
  //     is moved to finishing_list with stop_when_idle set. The main loop
  //     gives back its slot and reports the DTR as failed straight away, and
  //     reap_finished() sends the object through STOPPING when the start
  //     thread eventually returns.
  //   - Stop timeout: if STOPPING takes longer than START_STOP_TIMEOUT the
  //     main loop reports the DTR itself. The object still waits on
  //     finishing_list for its thread.
  //   - Shutdown: everything on dtr_list is moved to STOPPING and the main
  //     loop waits up to SHUTDOWN_DRAIN_TIMEOUT for finishing_list to drain.
  //     Objects whose threads are still running after that are detached
  //     (parent cleared) and never freed.
  //
  // Rules that hold throughout:
  //   - dtr_list is shared with receiveDTR() and cancelDTR() and guarded by
  //     dtr_list_lock. finishing_list is used by the main loop thread only.
  //   - Only the main loop takes objects off either list, moves them between
  //     states or deletes them, and it deletes one only when thread_count
  //     shows that no start or stop thread refers to it.
  //   - While the main loop is running, the start and stop threads never
  //     work on an object at the same time: the stop thread is not created
  //     until the start thread has cleared starting, which is the last thing
  //     it does. Shutdown is the exception. It stops STARTING transfers as
  //     well, so a start thread may set comm after the stop thread has been
  //     and gone. That Comm object is released when the object is deleted.
  //   - A DTR is handed back to the Scheduler exactly once (report_dtr() and
  //     the reported flag), whoever gets there first.

  /// State of one transfer and wrapper around its DataDeliveryComm
  class DataDelivery::delivery_t {
    public:
    /// Fixed when the object is created and never assigned again, so these
    /// may be read without taking the lock below.
    DTR_ptr dtr;
    TransferParameters params;

    /// Non-zero while a start or stop thread refers to this object.
    Arc::SimpleCounter thread_count;

    /// Guards every member below. The start thread, the stop thread and the
    /// main loop may each change these while the others are running.
    std::mutex lock;
    /// Owner, so threads can release start slots and wake the main loop.
    /// Cleared if the main loop exits while a thread is still running, so a
    /// thread that wakes up afterwards does not use a destroyed DataDelivery.
    /// Both the clearing and every use happen under the lock, so a thread
    /// which reads it as set is holding off the main loop that would destroy
    /// it.
    DataDelivery* parent;
    /// Handle on the delivery process or remote transfer. Unset until the
    /// start thread has created it, and again once the stop thread has taken
    /// it away to release it. Creating it starts the transfer and deleting it
    /// kills the transfer if it is still running.
    DataDeliveryComm* comm;
    /// Set by cancelDTR() and never cleared. The main loop acts on it by
    /// tearing the transfer down, and the teardown then removes whatever was
    /// written to the destination.
    bool cancelled;
    /// True while the start thread is running
    bool starting;
    /// True while one of the parent's concurrent start slots is held for this
    /// object. Needed because either the start thread or the main loop giving
    /// up on it may be the one to release the slot, and only one of them may.
    bool start_slot_held;
    /// Set when the main loop stops waiting for a start that is taking too
    /// long. The transfer is torn down in the normal way once that thread
    /// returns, rather than on the main loop, which must not block on it.
    bool stop_when_idle;
    /// Set by the main loop when the destination has to be removed during
    /// teardown, so that the removal, which may talk to a remote storage
    /// element, does not happen in the main loop
    bool cleanup_destination;
    /// True once the DTR has been handed back to the Scheduler. Either the
    /// teardown or, if that is taking too long, the main loop may be the one
    /// to do it, and the Scheduler must not be given the same DTR twice.
    /// Also set without reporting when the main loop detaches the object at
    /// shutdown, as nothing will take the DTR back then.
    bool reported;
    /// Point at which a running start or stop is given up on
    Arc::Time deadline;
    /// True once an overrun of the deadline has been dealt with (logged and
    /// the DTR given back), so that happens only once
    bool overdue_logged;

    delivery_t(DataDelivery* parent, DTR_ptr request, const TransferParameters& params);
    ~delivery_t();

    /// Give back the start slot held for this object, if it still holds one.
    /// Lock must be held.
    void release_start_slot_locked();
    /// Wake the main loop so it looks at this object without waiting for
    /// the next pass. Lock must be held.
    void wake_parent_locked();
  };

  DataDelivery::delivery_t::delivery_t(DataDelivery* parent, DTR_ptr request,
                                       const TransferParameters& params)
    :dtr(request),params(params),parent(parent),comm(NULL),cancelled(false),
     starting(false),start_slot_held(false),stop_when_idle(false),
     cleanup_destination(false),reported(false),overdue_logged(false) {}

  DataDelivery::delivery_t::~delivery_t() {
    if (comm) delete comm;
  }

  void DataDelivery::delivery_t::release_start_slot_locked() {
    if (!start_slot_held) {
      return;
    }
    start_slot_held = false;
    if (parent) {
      --(parent->start_slots_in_use);
    }
  }

  void DataDelivery::delivery_t::wake_parent_locked() {
    if (parent) {
      parent->state_changed.signal();
    }
  }

  /// Seconds a start or stop thread is given to finish before the main loop
  /// stops waiting for it and reports the DTR back
  static const int START_STOP_TIMEOUT = 300;
  /// Seconds shutdown waits for the teardown threads before giving up and
  /// detaching whatever is left
  static const int SHUTDOWN_DRAIN_TIMEOUT = 300;

  DataDelivery::DataDelivery()
    : start_slots_in_use(0), max_concurrent_starts(16),
      delivery_state(INITIATED) {
  }

  void DataDelivery::SetStartConcurrency(unsigned int starts) {
    max_concurrent_starts = std::max(1u, starts);
  }

  bool DataDelivery::start() {
    if(delivery_state == RUNNING || delivery_state == TO_STOP) return false;
    delivery_state = RUNNING;
    Arc::CreateThreadFunction(&main_thread,this);
    return true;
  }

  void DataDelivery::receiveDTR(DTR_ptr dtr) {
    if(!(*dtr)) {
      logger.msg(Arc::ERROR, "Received invalid DTR");
      dtr->set_error_status(DTRErrorStatus::INTERNAL_LOGIC_ERROR, DTRErrorStatus::ERROR_UNKNOWN, "Invalid DTR");
      dtr->set_status(DTRStatus::TRANSFERRED);
      DTR::push(dtr, SCHEDULER);
      return;
    }
    dtr->get_logger()->msg(Arc::INFO, "Delivery received new DTR %s with source: %s, destination: %s",
               dtr->get_id(), dtr->get_source()->CurrentLocation().str(), dtr->get_destination()->CurrentLocation().str());

    dtr->set_status(DTRStatus::TRANSFERRING);
    delivery_t* d = new delivery_t(this, dtr, transfer_params);
    {
      std::lock_guard<Arc::SimpleCondition> l(dtr_list_lock);
      dtr_list.push_back(d);
    }
    state_changed.signal();
    return;
  }

  bool DataDelivery::cancelDTR(DTR_ptr request) {
    if(!request) {
      logger.msg(Arc::ERROR, "Received no DTR");
      return false;
    }
    if(!(*request)) {
      logger.msg(Arc::ERROR, "Received invalid DTR");
      request->set_status(DTRStatus::ERROR);
      return false;
    }
    {
      std::lock_guard<Arc::SimpleCondition> l(dtr_list_lock);
      for (delivery_t* dp : dtr_list) {
        if (dp->dtr->get_id() == request->get_id()) {
          request->get_logger()->msg(Arc::INFO, "Cancelling DTR %s with source: %s, destination: %s",
                     request->get_id(), request->get_source()->str(), request->get_destination()->str());
          {
            std::unique_lock<std::mutex> pl(dp->lock);
            dp->cancelled = true;
          }
          dp->dtr->set_status(DTRStatus::TRANSFERRING_CANCEL);
          state_changed.signal();
          return true;
        }
      }
    }
    // DTR is not in the active transfer list, either because it has finished
    // and been reported already or because it is still being torn down. Every
    // transfer which leaves the list is reported, by its teardown or, if that
    // overruns, by the main loop, so reporting it here as well would be a
    // second hand-back of the same DTR to the Scheduler.
    request->get_logger()->msg(Arc::WARNING, "DTR %s requested cancel but no active transfer",
                   request->get_id());
    return true;
  }

  bool DataDelivery::stop() {
    if(delivery_state != RUNNING) return false;
    delivery_state = TO_STOP;
    state_changed.signal();
    data_delivery_exiting.wait();
    delivery_state = STOPPED;
    return true;
  }

  void DataDelivery::SetTransferParameters(const TransferParameters& params) {
    transfer_params = params;
  }

  void DataDelivery::start_delivery(void* arg) {
    delivery_t* dp = (delivery_t*)arg;

    // Creating the Comm object is what actually starts the transfer. For a
    // remote delivery service that is a connection, a TLS handshake and a
    // request, so it is done here rather than in the main loop.
    DataDeliveryComm* comm = DataDeliveryComm::CreateInstance(dp->dtr, dp->params);

    std::unique_lock<std::mutex> l(dp->lock);
    dp->comm = comm;
    dp->starting = false;
    // The main loop may already have given up on this transfer and released
    // the slot itself, in which case releasing it here does nothing.
    dp->release_start_slot_locked();
    dp->wake_parent_locked();
  }

  void DataDelivery::stop_delivery(void* arg) {
    delivery_t* dp = (delivery_t*)arg;
    DTR_ptr tmp = dp->dtr;

    bool cancelled;
    bool cleanup;
    DataDeliveryComm* comm;
    {
      std::unique_lock<std::mutex> l(dp->lock);
      cancelled = dp->cancelled;
      cleanup = dp->cleanup_destination;
      comm = dp->comm;
      dp->comm = NULL;
    }
    // Outside the lock: releasing a remote transfer waits for its poller and,
    // if it is still running, sends a cancel, and the main loop takes this
    // lock on every pass.
    delete comm;

    // Read as late as possible: releasing the delivery process just above can
    // itself take long enough for the main loop to give up and report the DTR.
    bool reported;
    {
      std::unique_lock<std::mutex> l(dp->lock);
      reported = dp->reported;
    }

    if (reported) {
      // The main loop stopped waiting for this teardown and gave the DTR back,
      // so the Scheduler owns it and may already be retrying it. A retry
      // writes the same destination, and this is the previous attempt
      // finishing late, so removing anything now would be removing the
      // retry's work.
      tmp->get_logger()->msg(Arc::WARNING, "Transfer was given back before teardown finished,"
                                           " leaving the destination alone");
    } else if (cleanup) {
      // Losing contact with the delivery process leaves a partial file behind.
      // Removing it may involve talking to a remote storage element, which is
      // why it happens here and not in the main loop.
      delete_dtr_destination(tmp);
    } else if (cancelled || tmp->error()) {
      // In case transfer finished before getting cancel signal, delete destination
      tmp->get_destination()->Remove();
    }

    // Reporting back to the Scheduler happens only now, after the Comm object
    // has been released, so a DTR is normally not handed back while something
    // still refers to it. If this teardown overran its deadline the main loop
    // will already have reported it, and this does nothing.
    report_dtr(dp);

    std::unique_lock<std::mutex> l(dp->lock);
    dp->wake_parent_locked();
  }

  void DataDelivery::report_dtr(delivery_t* dp) {
    {
      std::unique_lock<std::mutex> l(dp->lock);
      if (dp->reported) {
        return;
      }
      dp->reported = true;
    }
    // Outside the lock: pushing runs the Scheduler's callbacks, which take
    // their own locks.
    DTR_ptr tmp = dp->dtr;
    tmp->get_job_perf_record().End("SchedulerTransferTime_"+tmp->get_delivery_endpoint().Host());
    tmp->set_status(DTRStatus::TRANSFERRED);
    DTR::push(tmp, SCHEDULER);
  }

  void DataDelivery::begin_delivery_stop(delivery_t* dp) {
    {
      std::unique_lock<std::mutex> l(dp->lock);
      dp->deadline = Arc::Time() + Arc::Period(START_STOP_TIMEOUT);
      dp->overdue_logged = false;
    }
    if (!Arc::CreateThreadFunction(&stop_delivery, dp, &dp->thread_count)) {
      // No thread available, so do it here. This blocks the main loop, but
      // only when the system is already out of threads.
      dp->dtr->get_logger()->msg(Arc::WARNING, "Failed to start thread to stop delivery,"
                                               " releasing transfer in the main loop");
      stop_delivery(dp);
    }
    // Also when torn down just above: a start thread may still be on its way
    // out, so freeing dp is left to reap_finished(), which waits for that.
    finishing_list.push_back(dp);
  }

  void DataDelivery::reap_finished(void) {
    Arc::Time now;
    for (delivery_iter i = finishing_list.begin(); i != finishing_list.end();) {
      delivery_t* dp = *i;
      // Safe to free or tear down only once no thread refers to the object.
      // Objects whose thread never returns simply stay on the list.
      if (dp->thread_count.get() == 0) {
        bool stop_now;
        {
          std::unique_lock<std::mutex> l(dp->lock);
          stop_now = dp->stop_when_idle;
          dp->stop_when_idle = false;
        }
        i = finishing_list.erase(i);
        // A start the main loop gave up on has not been torn down yet. Its DTR
        // was reported when it was given up on. Now that its thread is gone
        // it can go through the same path as every other transfer, which
        // releases the delivery process off the main loop.
        if (stop_now) {
          begin_delivery_stop(dp);
        } else {
          delete dp;
        }
        continue;
      }
      bool overdue = false;
      {
        std::unique_lock<std::mutex> l(dp->lock);
        if (!dp->overdue_logged && now > dp->deadline) {
          dp->overdue_logged = true;
          overdue = true;
        }
      }
      if (overdue) {
        dp->dtr->get_logger()->msg(Arc::ERROR, "Delivery object for DTR %s has not been released"
                                               " after %i seconds", dp->dtr->get_id(), START_STOP_TIMEOUT);
        // Give the DTR back for the same reason as on a start which overran:
        // it cannot wait for a thread which is not coming back. The object
        // stays here until its thread returns, however long that takes.
        report_dtr(dp);
      }
      ++i;
    }
  }

  // Delete DTR destination, called after losing contact with delivery process
  static void delete_dtr_destination(DTR_ptr dtr) {
    Arc::URL dest(dtr->get_destination()->CurrentLocation());
    // Check for TURL
    if (!dtr->get_destination()->TransferLocations().empty()) {
      dest = dtr->get_destination()->TransferLocations().front();
    }
    // Check for cache file
    if ((dtr->get_cache_state() == CACHEABLE) && !dtr->get_cache_file().empty()) {
      dest = dtr->get_cache_file();
    }
    dtr->get_logger()->msg(Arc::VERBOSE, "Cleaning up after failure: deleting %s", dest.str());
    Arc::DataHandle h(dest, dtr->get_usercfg());
    if (h) h->Remove();
  }

  DataDelivery::delivery_iter DataDelivery::first_transfer(void) {
    std::lock_guard<Arc::SimpleCondition> l(dtr_list_lock);
    return dtr_list.begin();
  }

  bool DataDelivery::at_end(delivery_iter d) {
    std::lock_guard<Arc::SimpleCondition> l(dtr_list_lock);
    return d == dtr_list.end();
  }

  DataDelivery::delivery_iter DataDelivery::skip_transfer(delivery_iter d) {
    std::lock_guard<Arc::SimpleCondition> l(dtr_list_lock);
    return ++d;
  }

  DataDelivery::delivery_iter DataDelivery::take_transfer(delivery_iter d) {
    std::lock_guard<Arc::SimpleCondition> l(dtr_list_lock);
    return dtr_list.erase(d);
  }

  DataDelivery::delivery_iter DataDelivery::check_starting(delivery_iter d, const Arc::Time& deadline) {
    // A transfer that is still being started cannot be touched until its
    // thread has finished with it, whether it is being cancelled or not.
    if (!(Arc::Time() > deadline)) {
      return skip_transfer(d);
    }
    delivery_t* dp = *d;
    d = take_transfer(d);

    // Give the slot back now. The thread holding it is by definition
    // not coming back soon, and leaving the slot taken would shrink
    // the number of starts allowed at once for the rest of the run.
    {
      std::unique_lock<std::mutex> l(dp->lock);
      dp->release_start_slot_locked();
      dp->stop_when_idle = true;
      // Reported just below, so reap_finished() need not log it again
      dp->overdue_logged = true;
    }

    dp->dtr->get_logger()->msg(Arc::ERROR, "Starting transfer timed out after %i seconds",
                               START_STOP_TIMEOUT);
    dp->dtr->set_error_status(DTRErrorStatus::INTERNAL_PROCESS_ERROR,
                              DTRErrorStatus::NO_ERROR_LOCATION,
                              "Timed out starting delivery");
    // Send the retry somewhere else, as the failure to start path
    // does. The abandoned start cancels by DTR id when it finally
    // returns, and a retry carries the same id, so a retry to this
    // same service is what that cancel would find.
    if (dp->dtr->get_delivery_endpoint() != DTR::LOCAL_DELIVERY) {
      dp->dtr->add_problematic_delivery_service(dp->dtr->get_delivery_endpoint());
    }
    // Hand the DTR back now rather than waiting for the thread.
    // Nothing else times out a DTR which is in delivery, so waiting
    // would leave the job staging for as long as the thread is stuck,
    // and hold up the Scheduler's shutdown, which waits until it has
    // no DTRs left.
    report_dtr(dp);
    // The thread is still using dp, so the transfer is torn down by
    // reap_finished() once the thread returns, rather than here.
    finishing_list.push_back(dp);
    return d;
  }

  DataDelivery::delivery_iter DataDelivery::start_queued(delivery_iter d) {
    // Starts are performed in parallel, up to a limit, because each one
    // costs a round trip to the delivery service. Transfers over the
    // limit are picked up on a later pass.
    if (start_slots_in_use >= max_concurrent_starts) {
      return skip_transfer(d);
    }
    delivery_t* dp = *d;
    dp->dtr->get_job_perf_record().Start(dp->dtr->get_short_id());

    {
      std::unique_lock<std::mutex> l(dp->lock);
      dp->starting = true;
      // Taking the slot is the flag and the count together, as giving it
      // back in release_start_slot_locked() is, so that the two never
      // disagree about whether this object is holding one.
      dp->start_slot_held = true;
      ++start_slots_in_use;
      dp->deadline = Arc::Time() + Arc::Period(START_STOP_TIMEOUT);
      dp->overdue_logged = false;
    }
    if (Arc::CreateThreadFunction(&start_delivery, dp, &dp->thread_count)) {
      return skip_transfer(d);
    }

    // No thread available, so the start cannot happen: undo and fail the DTR
    {
      std::unique_lock<std::mutex> l(dp->lock);
      dp->starting = false;
      dp->release_start_slot_locked();
    }
    d = take_transfer(d);

    dp->dtr->set_error_status(DTRErrorStatus::INTERNAL_PROCESS_ERROR,
                              DTRErrorStatus::NO_ERROR_LOCATION,
                              "Failed to start thread to start delivery");
    report_dtr(dp);
    // No thread was created, so nothing else refers to dp
    delete dp;
    return d;
  }

  DataDelivery::delivery_iter DataDelivery::poll_running(delivery_iter d, DataDeliveryComm* comm) {
    delivery_t* dp = *d;
    // Read before the status, not after. The poller sets a finished status
    // and then marks the Comm object as no longer active, so in this order a
    // transfer seen as not active already has its final status. The other
    // way round, one which finishes between the two reads would look like one
    // which was lost while still running.
    bool comm_active = *comm;
    DataDeliveryComm::Status status = comm->GetStatus();
    dp->dtr->set_bytes_transferred(status.transferred);

    if((status.commstatus == DataDeliveryComm::CommExited) ||
       (status.commstatus == DataDeliveryComm::CommClosed) ||
       (status.commstatus == DataDeliveryComm::CommFailed)) {
      // Transfer finished - either successfully or with error
      d = take_transfer(d);

      if ((status.commstatus == DataDeliveryComm::CommFailed) ||
          (status.error != DTRErrorStatus::NONE_ERROR)) {

        if (status.error == DTRErrorStatus::NONE_ERROR) {
          // Lost track of process - destination is deleted during teardown
          // so it can be tried again
          std::unique_lock<std::mutex> l(dp->lock);
          dp->cleanup_destination = true;
          status.error = DTRErrorStatus::INTERNAL_PROCESS_ERROR;
        }
        dp->dtr->set_error_status(status.error,status.error_location,
                 status.error_desc[0]?status.error_desc:comm->GetError().c_str());
      }
      else if (status.checksum[0]) {
        dp->dtr->get_destination()->SetCheckSum(status.checksum);
      }
      dp->dtr->get_logger()->msg(Arc::INFO, "Transfer finished: %llu bytes transferred %s", status.transferred,
                                 (status.checksum[0] ? ": checksum "+std::string(status.checksum) : " "));
      timespec dummy;
      dp->dtr->get_job_perf_log().Log("DeliveryTransferTime_"+dp->dtr->get_delivery_endpoint().Host(),
               dp->dtr->get_short_id()+"\t"+Arc::tostring(status.transfer_time), dummy, dummy);
      dp->dtr->set_transfer_time(status.transfer_time);

      begin_delivery_stop(dp);
      return d;
    }
    if(!comm_active) {
      // Error happened - either delivery process is stuck or could not start
      d = take_transfer(d);
      std::string comm_err = comm->GetError();

      if (status.commstatus == DataDeliveryComm::CommInit) {
        if (comm_err.empty()) {
          comm_err = "Failed to start delivery process";
        }
        if (dp->dtr->get_delivery_endpoint() == DTR::LOCAL_DELIVERY) {
          // Serious problem, so mark permanent error
          dp->dtr->set_error_status(DTRErrorStatus::INTERNAL_LOGIC_ERROR,
                                    DTRErrorStatus::ERROR_TRANSFER,
                                    comm_err);
        }
        else {
          // Failing to start on remote service should be retried
          dp->dtr->add_problematic_delivery_service(dp->dtr->get_delivery_endpoint());
          dp->dtr->set_error_status(DTRErrorStatus::INTERNAL_PROCESS_ERROR,
                                    DTRErrorStatus::ERROR_TRANSFER,
                                    comm_err);
        }
      }
      else {
        if (comm_err.empty()) {
          comm_err = "Connection with delivery process lost";
        }
        // destination is deleted during teardown so it can be tried again
        std::unique_lock<std::mutex> l(dp->lock);
        dp->cleanup_destination = true;
        dp->dtr->set_error_status(DTRErrorStatus::INTERNAL_PROCESS_ERROR,
                                  DTRErrorStatus::ERROR_TRANSFER,
                                  comm_err);
      }
      begin_delivery_stop(dp);
      return d;
    }
    return skip_transfer(d);
  }

  void DataDelivery::process_transfers(void) {
    // No increment here: every branch below moves d on itself
    for (delivery_iter d = first_transfer(); !at_end(d);) {
      delivery_t* dp = *d;

      // Take a consistent view of the object. The start thread and
      // cancelDTR() may change it as soon as the lock is released, but only
      // in ways the next pass picks up, and comm is not released until the
      // main loop has taken the transfer off the list.
      bool cancelled;
      bool starting;
      Arc::Time deadline;
      DataDeliveryComm* comm;
      {
        std::unique_lock<std::mutex> l(dp->lock);
        cancelled = dp->cancelled;
        starting = dp->starting;
        deadline = dp->deadline;
        comm = dp->comm;
      }

      // Each branch either steps over the transfer or takes it off dtr_list,
      // and returns the next one to look at. The order matters: see the
      // description of the states at the top of this file.
      if (starting) {
        // STARTING
        d = check_starting(d, deadline);
      } else if (cancelled) {
        // QUEUED or RUNNING, and cancelled. Releasing the delivery object
        // kills the transfer, and the DTR is reported back only once that
        // has happened.
        d = take_transfer(d);
        begin_delivery_stop(dp);
      } else if (!comm) {
        // QUEUED
        d = start_queued(d);
      } else {
        // RUNNING
        d = poll_running(d, comm);
      }
    }
  }

  void DataDelivery::stop_all_transfers(void) {
    // Kill any transfers still running
    for (delivery_iter d = first_transfer(); !at_end(d);) {
      delivery_t* dp = *d;
      d = take_transfer(d);
      begin_delivery_stop(dp);
    }

    // Wait for the teardown threads to finish, but not forever
    Arc::Time shutdown_deadline(Arc::Time() + Arc::Period(SHUTDOWN_DRAIN_TIMEOUT));
    while (!finishing_list.empty() && Arc::Time() < shutdown_deadline) {
      reap_finished();
      if (finishing_list.empty()) {
        break;
      }
      state_changed.wait(100);
    }
    if (!finishing_list.empty()) {
      logger.msg(Arc::WARNING, "%u delivery objects were not released before shutdown",
                 (unsigned int)finishing_list.size());
      // This object may be destroyed as soon as this thread returns, so cut
      // the threads still running loose from it. Taking the lock is what makes
      // that safe: a thread which has read parent as set holds the lock, so it
      // finishes using this object before the detach, and hence before the
      // destructor, can proceed. The objects themselves are left for those
      // threads and are not reclaimed.
      for (delivery_t* dp : finishing_list) {
        std::unique_lock<std::mutex> l(dp->lock);
        dp->parent = NULL;
        // Nothing will take the DTR back any more, and the Scheduler may be
        // gone by the time the thread finishes, so it must not report it.
        dp->reported = true;
      }
      finishing_list.clear();
    }
  }

  void DataDelivery::main_thread (void* arg) {
    DataDelivery* it = (DataDelivery*)arg;
    it->main_thread();
  }

  void DataDelivery::main_thread (void) {
    // disconnect from root logger so
    // messages are logged to per-DTR Logger
    Arc::Logger::getRootLogger().setThreadContext();
    Arc::Logger::getRootLogger().removeDestinations();
    Arc::Logger::getRootLogger().setThreshold(DTR::LOG_LEVEL);

    while(delivery_state != TO_STOP){
      // Release objects whose start or stop thread has finished
      reap_finished();
      // Start, poll and tear down the transfers on dtr_list
      process_transfers();
      // Go through main loop every tenth of a second or when a transfer
      // arrives, starts or finishes
      state_changed.wait(100);
    }
    stop_all_transfers();

    logger.msg(Arc::INFO, "Data delivery loop exited");
    data_delivery_exiting.signal();
  }

} // namespace DataStaging
