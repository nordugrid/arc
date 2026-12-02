#ifndef DATA_DELIVERY_H_
#define DATA_DELIVERY_H_

#include <atomic>
#include <list>

#include <arc/DateTime.h>
#include <arc/Logger.h>
#include <arc/Thread.h>
#include "DTR.h"
#include "DTRList.h"
#include "DTRStatus.h"

namespace DataStaging {

  class DataDeliveryComm;

  /// DataDelivery transfers data between specified physical locations.
  /**
   * start() must be called to start the delivery thread for processing DTRs
   * and stop() should be called to stop it (this waits for all data transfers
   * to exit). stop() is also called in the destructor.
   *
   * All meta-operations for a DTR such as resolving replicas must be done
   * before sending to DataDelivery. Calling receiveDTR() starts a new process
   * which performs data transfer as specified in DTR.
   * \ingroup datastaging
   * \headerfile DataDelivery.h arc/data-staging/DataDelivery.h
   */
  class DataDelivery: public DTRCallback {	

   private:

    /// lock for DTRs list
    Arc::SimpleCondition dtr_list_lock;

    /// State of one transfer and wrapper around its delivery process handler
    class delivery_t;
    /// DTRs which delivery process has in its queue
    std::list<delivery_t*> dtr_list;

    /// Transfers being torn down, or whose start or stop thread has not
    /// returned yet. Entries are torn down or deleted once no thread refers
    /// to them, and detached from this object if the main loop exits while one
    /// still does.
    std::list<delivery_t*> finishing_list;

    /// Number of start slots in use. A start the main loop has given up on no
    /// longer holds one, even if its thread is still running.
    std::atomic<unsigned int> start_slots_in_use;

    /// Maximum number of transfers that may be in the start state at the
    /// same time
    unsigned int max_concurrent_starts;

    /// Transfer limits
    TransferParameters transfer_params;

    /// Logger object
    static Arc::Logger logger;

    /// Flag describing delivery state. Used to decide whether to keep running main loop
    ProcessState delivery_state;

    /// Condition to signal end of running
    Arc::SimpleCondition data_delivery_exiting;

    /// Condition on which main thread waits, so it can wake up immediately
    /// when a transfer arrives, starts, finishes or is cancelled
    Arc::SimpleCondition state_changed;

    /// Thread to start new Delivery process
    static void start_delivery(void* arg);

    /// Thread to stop Delivery process
    static void stop_delivery(void* arg);

    /// Begin tearing down a transfer.
    /**
     * Moves dp to finishing_list and starts a thread which releases the
     * delivery process, performs any destination cleanup and finally reports
     * the DTR back to the Scheduler. The report happens in that thread rather
     * than here so that it still comes after the Comm object has finished with
     * the DTR, without the main loop having to wait for it.
     */
    void begin_delivery_stop(delivery_t* dp);

    /// Hand the DTR back to the Scheduler, at most once per transfer.
    /**
     * The teardown normally does this, once it has released the delivery
     * process. The main loop does it instead when a start or a teardown
     * overruns its deadline, since nothing else times out a DTR which is in
     * delivery, or when no start thread could be created. Whichever gets
     * there first, the other does nothing.
     *
     * Does not touch the DataDelivery, so it is still safe to call from a
     * thread which has been detached from one that is shutting down.
     */
    static void report_dtr(delivery_t* dp);

    /// One pass of the main loop over finishing_list.
    /**
     * Deletes entries whose threads have returned, begins the teardown of
     * starts which were given up on, and reports the DTR of any entry whose
     * thread has overrun its deadline.
     */
    void reap_finished(void);

    typedef std::list<delivery_t*>::iterator delivery_iter;

    // dtr_list is shared with receiveDTR() and cancelDTR(), so the main loop
    // walks it through these, which take dtr_list_lock for each step rather
    // than holding it across the work done on a transfer.
    /// First transfer on dtr_list
    delivery_iter first_transfer(void);
    /// True if d is past the last transfer on dtr_list
    bool at_end(delivery_iter d);
    /// Step over a transfer which stays on dtr_list
    delivery_iter skip_transfer(delivery_iter d);
    /// Take a transfer off dtr_list. The caller then owns it and must either
    /// tear it down, put it on finishing_list or delete it.
    delivery_iter take_transfer(delivery_iter d);

    // One pass of the main loop over one transfer, by state. Each returns
    // the next transfer to look at, having either stepped over this one or
    // taken it off dtr_list.
    /// Transfer being started: give up on it if the start has overrun
    delivery_iter check_starting(delivery_iter d, const Arc::Time& deadline);
    /// Transfer not started yet: if a start slot is free, begin starting it
    /// in a start_delivery() thread, without waiting for it
    delivery_iter start_queued(delivery_iter d);
    /// Transfer under way: poll it and tear it down if it has ended
    delivery_iter poll_running(delivery_iter d, DataDeliveryComm* comm);

    /// One pass of the main loop over dtr_list
    void process_transfers(void);
    /// Shutdown: tear down everything and wait, for a while, for it to finish
    void stop_all_transfers(void);

    /// Static version of main_thread, used when thread is created
    static void main_thread(void* arg);
    /// Main thread, which runs until stopped
    void main_thread(void);

    /// Copy constructor is private because DataDelivery should not be copied
    DataDelivery(const DataDelivery&);
    /// Assignment constructor is private because DataDelivery should not be copied
    DataDelivery& operator=(const DataDelivery&);

   public:
      
    /// Constructor.
    DataDelivery();
    /// Destructor calls stop() and waits for cancelled processes to exit.
    ~DataDelivery() { stop(); };

    /// Pass a DTR to Delivery.
    /**
     * This method is called by the scheduler to pass a DTR to the delivery.
     * The DataDelivery starts the data transfer either using a local process
     * or by sending a request to a remote delivery service, and then returns.
     * DataDelivery's own thread then monitors the transfer.
     */
    virtual void receiveDTR(DTR_ptr request);

    /// Stop the transfer corresponding to the given DTR.
    bool cancelDTR(DTR_ptr request);

    /// Start the Delivery thread, which runs until stop() is called.
    bool start();

    /// Tell the delivery to stop all transfers and threads and exit.
    bool stop();

    /// Set transfer limits.
    void SetTransferParameters(const TransferParameters& params);

    /// Set how many transfers may be in the process of starting at once.
    /**
     * Starting a transfer on a remote delivery service costs a connection, a
     * TLS handshake and a request, so starts are performed in parallel rather
     * than one after another. Beyond this many concurrent starts the remaining
     * transfers wait for the next pass of the main loop.
     */
    void SetStartConcurrency(unsigned int starts);

  };   
  
} // namespace DataStaging
#endif /*DATA_DELIVERY_H_*/
