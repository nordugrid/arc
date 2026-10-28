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

  /// Wrapper class around DataDeliveryComm
  class DataDelivery::delivery_pair_t {
    public:
    /// Fixed when the object is created and never assigned again, so these
    /// may be read without taking the lock below.
    DTR_ptr dtr;
    TransferParameters params;

    /// Non-zero while a start or stop thread refers to this object.
    /// Synchronises itself, so the lock below does not cover it either.
    Arc::SimpleCounter thread_count;

    /// Guards every member below. The start thread, the stop thread and the
    /// main loop may each change these while the others are running.
    std::mutex lock;
    /// Owner, so threads can release start slots and wake the main loop.
    /// Cleared if the loop exits while a thread is still running, so a thread
    /// that wakes up afterwards does not use a destroyed DataDelivery. Both
    /// the clearing and every use happen under the lock, so a thread which
    /// reads it as set is holding off the loop that would destroy it.
    DataDelivery* parent;
    DataDeliveryComm* comm;
    bool cancelled;
    /// True while the start thread is running
    bool starting;
    /// True while one of the parent's concurrent start slots is held for this
    /// object. Needed because either the start thread or the loop giving up on
    /// it may be the one to release the slot, and only one of them may.
    bool start_slot_held;
    /// Set when the loop stops waiting for a start that is taking too long.
    /// The transfer is torn down in the normal way once that thread returns,
    /// rather than on the loop, which must not block on it.
    bool stop_when_idle;
    /// Set by the main loop when the destination has to be removed during
    /// teardown, so that the removal, which may talk to a remote storage
    /// element, does not happen in the main loop
    bool cleanup_destination;
    /// True once the DTR has been handed back to the Scheduler. Either the
    /// teardown or, if that is taking too long, the main loop may be the one
    /// to do it, and the Scheduler must not be given the same DTR twice.
    /// Also set without reporting when the loop detaches the object at
    /// shutdown, as nothing will take the DTR back then.
    bool reported;
    /// Point at which a running start or stop is given up on
    Arc::Time deadline;
    /// True once an overrun of the deadline has been dealt with (logged and
    /// the DTR given back), so that happens only once
    bool overdue_logged;

    delivery_pair_t(DataDelivery* parent, DTR_ptr request, const TransferParameters& params);
    ~delivery_pair_t();

    /// Give back the start slot held for this object, if it still holds one.
    /// Lock must be held.
    void release_start_slot();
    /// Wake the owning loop so it looks at this object without waiting for
    /// the next pass. Lock must be held.
    void wake_parent();
  };

  DataDelivery::delivery_pair_t::delivery_pair_t(DataDelivery* parent, DTR_ptr request,
                                                 const TransferParameters& params)
    :dtr(request),params(params),parent(parent),comm(NULL),cancelled(false),
     starting(false),start_slot_held(false),stop_when_idle(false),
     cleanup_destination(false),reported(false),overdue_logged(false) {}

  DataDelivery::delivery_pair_t::~delivery_pair_t() {
    if (comm) delete comm;
  }

  void DataDelivery::delivery_pair_t::release_start_slot() {
    if (!start_slot_held) {
      return;
    }
    start_slot_held = false;
    if (parent) {
      --(parent->starts_in_flight);
    }
  }

  void DataDelivery::delivery_pair_t::wake_parent() {
    if (parent) {
      parent->cond.signal();
    }
  }

  /// Seconds a start or stop thread is given to finish before the loop stops
  /// waiting for it and reports the DTR back
  static const int START_STOP_TIMEOUT = 300;
  /// Seconds shutdown waits for the teardown threads before giving up and
  /// detaching whatever is left
  static const int SHUTDOWN_DRAIN_TIMEOUT = 300;

  DataDelivery::DataDelivery()
    : starts_in_flight(0), max_concurrent_starts(16),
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
    delivery_pair_t* d = new delivery_pair_t(this, dtr, transfer_params);
    dtr_list_lock.lock();
    dtr_list.push_back(d);
    dtr_list_lock.unlock();
    cond.signal();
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
    dtr_list_lock.lock();
    for (std::list<delivery_pair_t*>::iterator i = dtr_list.begin(); i != dtr_list.end(); ++i) {
      delivery_pair_t* ip = *i;
      if (ip->dtr->get_id() == request->get_id()) {
        request->get_logger()->msg(Arc::INFO, "Cancelling DTR %s with source: %s, destination: %s",
                   request->get_id(), request->get_source()->str(), request->get_destination()->str());
        {
          std::unique_lock<std::mutex> pl(ip->lock);
          ip->cancelled = true;
        }
        ip->dtr->set_status(DTRStatus::TRANSFERRING_CANCEL);
        dtr_list_lock.unlock();
        cond.signal();
        return true;
      }
    }
    // DTR is not in the active transfer list, either because it has finished
    // and been reported already or because it is still being torn down. Every
    // transfer which leaves the list is reported, by its teardown or, if that
    // overruns, by the main loop, so reporting it here as well would be a
    // second hand-back of the same DTR to the Scheduler.
    dtr_list_lock.unlock();
    request->get_logger()->msg(Arc::WARNING, "DTR %s requested cancel but no active transfer",
                   request->get_id());
    return true;
  }

  bool DataDelivery::stop() {
    if(delivery_state != RUNNING) return false;
    delivery_state = TO_STOP;
    cond.signal();
    run_signal.wait();
    delivery_state = STOPPED;
    return true;
  }

  void DataDelivery::SetTransferParameters(const TransferParameters& params) {
    transfer_params = params;
  }

  void DataDelivery::start_delivery(void* arg) {
    delivery_pair_t* dp = (delivery_pair_t*)arg;

    // Creating the Comm object is what actually starts the transfer. For a
    // remote delivery service that is a connection, a TLS handshake and a
    // request, so it is done here rather than in the main loop.
    DataDeliveryComm* comm = DataDeliveryComm::CreateInstance(dp->dtr, dp->params);

    std::unique_lock<std::mutex> l(dp->lock);
    dp->comm = comm;
    dp->starting = false;
    // The loop may already have given up on this transfer and released the
    // slot itself, in which case this does nothing.
    dp->release_start_slot();
    dp->wake_parent();
  }

  void DataDelivery::stop_delivery(void* arg) {
    delivery_pair_t* dp = (delivery_pair_t*)arg;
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
    // if it is still running, sends a cancel, and the loop takes this lock on
    // every pass.
    delete comm;

    // Read as late as possible: releasing the delivery process just above can
    // itself take long enough for the loop to give up and report the DTR.
    bool reported;
    {
      std::unique_lock<std::mutex> l(dp->lock);
      reported = dp->reported;
    }

    if (reported) {
      // The loop stopped waiting for this teardown and gave the DTR back, so
      // the Scheduler owns it and may already be retrying it. A retry writes
      // the same destination, and this is the previous attempt finishing
      // late, so removing anything now would be removing the retry's work.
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
    // still refers to it. If this teardown overran its deadline the loop will
    // already have reported it, and this does nothing.
    report_dtr(dp);

    std::unique_lock<std::mutex> l(dp->lock);
    dp->wake_parent();
  }

  void DataDelivery::report_dtr(delivery_pair_t* dp) {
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

  bool DataDelivery::begin_delivery_start(delivery_pair_t* dp) {
    {
      std::unique_lock<std::mutex> l(dp->lock);
      dp->starting = true;
      // Taking the slot is the flag and the count together, as giving it
      // back in release_start_slot() is, so that the two never disagree
      // about whether this object is holding one.
      dp->start_slot_held = true;
      ++starts_in_flight;
      dp->deadline = Arc::Time() + Arc::Period(START_STOP_TIMEOUT);
      dp->overdue_logged = false;
    }
    if (Arc::CreateThreadFunction(&start_delivery, dp, &dp->thread_count)) {
      return true;
    }

    std::unique_lock<std::mutex> l(dp->lock);
    dp->starting = false;
    dp->release_start_slot();
    return false;
  }

  void DataDelivery::begin_delivery_stop(delivery_pair_t* dp) {
    {
      std::unique_lock<std::mutex> l(dp->lock);
      dp->deadline = Arc::Time() + Arc::Period(START_STOP_TIMEOUT);
      dp->overdue_logged = false;
    }
    if (!Arc::CreateThreadFunction(&stop_delivery, dp, &dp->thread_count)) {
      // No thread available, so do it here. This blocks the loop, but only
      // when the system is already out of threads.
      dp->dtr->get_logger()->msg(Arc::WARNING, "Failed to start thread to stop delivery,"
                                               " releasing transfer in the main loop");
      stop_delivery(dp);
      // A start thread may still be on its way out, so leave freeing dp to
      // reap_finished(), which waits for that.
      finishing_list.push_back(dp);
      return;
    }
    finishing_list.push_back(dp);
  }

  void DataDelivery::reap_finished(void) {
    Arc::Time now;
    for (std::list<delivery_pair_t*>::iterator i = finishing_list.begin(); i != finishing_list.end();) {
      delivery_pair_t* dp = *i;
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
        // A start the loop gave up on has not been torn down yet, and its DTR
        // has not been reported. Now that its thread is gone it can go through
        // the same path as every other transfer, which releases the delivery
        // process off the loop and reports the DTR once that is done.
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

      dtr_list_lock.lock();
      std::list<delivery_pair_t*>::iterator d = dtr_list.begin();
      dtr_list_lock.unlock();
      for(;;) {
        dtr_list_lock.lock();
        if(d == dtr_list.end()) {
          dtr_list_lock.unlock();
          break;
        }
        dtr_list_lock.unlock();
        delivery_pair_t* dp = *d;

        // Take a consistent view of the object. The start thread and
        // cancelDTR() may change it as soon as the lock is released, but only
        // in ways the next pass picks up, and comm is not released until this
        // loop has taken the transfer off the list.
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

        // A transfer that is still being started cannot be touched until its
        // thread has finished with it, whether it is being cancelled or not.
        if (starting) {
          if (Arc::Time() > deadline) {
            dtr_list_lock.lock();
            d = dtr_list.erase(d);
            dtr_list_lock.unlock();

            // Give the slot back now. The thread holding it is by definition
            // not coming back soon, and leaving the slot taken would shrink
            // the number of starts allowed at once for the rest of the run.
            {
              std::unique_lock<std::mutex> l(dp->lock);
              dp->release_start_slot();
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
          } else {
            dtr_list_lock.lock();
            ++d;
            dtr_list_lock.unlock();
          }
          continue;
        }

        // check for cancellation
        if (cancelled) {
          dtr_list_lock.lock();
          d = dtr_list.erase(d);
          dtr_list_lock.unlock();
          // Releasing the delivery object kills the transfer, and the DTR is
          // reported back only once that has happened.
          begin_delivery_stop(dp);
          continue;
        }

        // check for new transfer
        if (!comm) {
          // Starts are performed in parallel, up to a limit, because each one
          // costs a round trip to the delivery service. Transfers over the
          // limit are picked up on a later pass.
          if (starts_in_flight >= max_concurrent_starts) {
            dtr_list_lock.lock();
            ++d;
            dtr_list_lock.unlock();
            continue;
          }
          dp->dtr->get_job_perf_record().Start(dp->dtr->get_short_id());

          if (!begin_delivery_start(dp)) {
            dtr_list_lock.lock();
            d = dtr_list.erase(d);
            dtr_list_lock.unlock();

            dp->dtr->set_error_status(DTRErrorStatus::INTERNAL_PROCESS_ERROR,
                                      DTRErrorStatus::NO_ERROR_LOCATION,
                                      "Failed to start thread to start delivery");
            report_dtr(dp);
            // No thread was created, so nothing else refers to dp
            delete dp;
          } else {
            dtr_list_lock.lock();
            ++d;
            dtr_list_lock.unlock();
          }
          continue;
        }

        // ongoing transfer - get status
        DataDeliveryComm::Status status;
        status = comm->GetStatus();
        dp->dtr->set_bytes_transferred(status.transferred);

        if((status.commstatus == DataDeliveryComm::CommExited) ||
           (status.commstatus == DataDeliveryComm::CommClosed) ||
           (status.commstatus == DataDeliveryComm::CommFailed)) {
          // Transfer finished - either successfully or with error
          dtr_list_lock.lock();
          d = dtr_list.erase(d);
          dtr_list_lock.unlock();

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
          continue;
        }
        if(!(*comm)) {
          // Error happened - either delivery process is stuck or could not start
          dtr_list_lock.lock();
          d = dtr_list.erase(d);
          dtr_list_lock.unlock();
          std::string comm_err = comm->GetError();

          if (status.commstatus == DataDeliveryComm::CommInit) {
            if (comm_err.empty()) comm_err = "Failed to start delivery process";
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
            if (comm_err.empty()) comm_err = "Connection with delivery process lost";
            // destination is deleted during teardown so it can be tried again
            std::unique_lock<std::mutex> l(dp->lock);
            dp->cleanup_destination = true;
            dp->dtr->set_error_status(DTRErrorStatus::INTERNAL_PROCESS_ERROR,
                                      DTRErrorStatus::ERROR_TRANSFER,
                                      comm_err);
          }
          begin_delivery_stop(dp);
          continue;
        }
        dtr_list_lock.lock();
        ++d;
        dtr_list_lock.unlock();
      }

      // Go through main loop every tenth of a second or when a transfer
      // arrives, starts or finishes
      cond.wait(100);
    }
    // Kill any transfers still running
    dtr_list_lock.lock();
    for (std::list<delivery_pair_t*>::iterator d = dtr_list.begin(); d != dtr_list.end();) {
      begin_delivery_stop(*d);
      d = dtr_list.erase(d);
    }
    dtr_list_lock.unlock();

    // Wait for the teardown threads to finish, but not forever
    Arc::Time shutdown_deadline(Arc::Time() + Arc::Period(SHUTDOWN_DRAIN_TIMEOUT));
    while (!finishing_list.empty() && Arc::Time() < shutdown_deadline) {
      reap_finished();
      if (finishing_list.empty()) {
        break;
      }
      cond.wait(100);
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
      for (std::list<delivery_pair_t*>::iterator i = finishing_list.begin();
           i != finishing_list.end(); ++i) {
        std::unique_lock<std::mutex> l((*i)->lock);
        (*i)->parent = NULL;
        // Nothing will take the DTR back any more, and the Scheduler may be
        // gone by the time the thread finishes, so it must not report it.
        (*i)->reported = true;
      }
      finishing_list.clear();
    }

    logger.msg(Arc::INFO, "Data delivery loop exited");
    run_signal.signal();
  }

  
} // namespace DataStaging
