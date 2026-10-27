#ifndef DTRLIST_H_
#define DTRLIST_H_

#include <arc/Thread.h>

#include "DTR.h"

namespace DataStaging {
  
  /// Global list of all active DTRs in the system.
  /**
   * This class contains several methods for filtering the list by owner, state
   * etc.
   * \ingroup datastaging
   * \headerfile DTRList.h arc/data-staging/DTRList.h
   */
  class DTRList {

    private:

      /// Internal list of DTRs
      std::list<DTR_ptr> DTRs;
  
      /// Lock to protect list during modification
      Arc::SimpleCondition Lock;

      /// Internal map of cacheable sources to the DTR responsible for each.
      /**
       * The owner is the single DTR allowed to touch the cache for that
       * source: either the one holding the cache lock and downloading, or,
       * when the lock is held elsewhere (another process or another host),
       * the one probing for it on everybody else's behalf. Holding the DTR
       * rather than a copy of its priority means the owner's priority is
       * always read live, and that only the owner can release the entry.
       */
      std::map<std::string, DTR_ptr> CachingSources;

      /// Lock to protect caching sources map during modification
      Arc::SimpleCondition CachingLock;

    public:

      /// Put a new DTR into the list.
      bool add_dtr(DTR_ptr DTRToAdd);

      /// Remove a DTR from the list.
      bool delete_dtr(DTR_ptr DTRToDelete);

      /// Filter the queue to select DTRs owned by a specified process.
      /**
       * @param OwnerToFilter The owner to filter on
       * @param FilteredList This list is filled with filtered DTRs
       */
      bool filter_dtrs_by_owner(StagingProcesses OwnerToFilter, std::list<DTR_ptr>& FilteredList);

      /// Returns the number of DTRs owned by a particular process
      int number_of_dtrs_by_owner(StagingProcesses OwnerToFilter);

      /// Filter the queue to select DTRs with particular status.
      /**
       * If we have only one common queue for all DTRs, this method is
       * necessary to make virtual queues for the DTRs about to go into the
       * pre-, post-processor or delivery stages.
       * @param StatusToFilter DTR status to filter on
       * @param FilteredList This list is filled with filtered DTRs
       */
      bool filter_dtrs_by_status(DTRStatus::DTRStatusType StatusToFilter, std::list<DTR_ptr>& FilteredList);
      
      /// Filter the queue to select DTRs with particular statuses.
      /**
       * @param StatusesToFilter Vector of DTR statuses to filter on
       * @param FilteredList This list is filled with filtered DTRs
       */
      bool filter_dtrs_by_statuses(const std::vector<DTRStatus::DTRStatusType>& StatusesToFilter,
                                   std::list<DTR_ptr>& FilteredList);

      /// Filter the queue to select DTRs with particular statuses.
      /**
       * @param StatusesToFilter Vector of DTR statuses to filter on
       * @param FilteredList This map is filled with filtered DTRs,
       * one list per state.
       */
      bool filter_dtrs_by_statuses(const std::vector<DTRStatus::DTRStatusType>& StatusesToFilter,
                                   std::map<DTRStatus::DTRStatusType, std::list<DTR_ptr> >& FilteredList);

      /// Select DTRs that are about to go to the specified process.
      /**
       * This selection is actually a virtual queue for pre-, post-processor
       * and delivery.
       * @param NextReceiver The process to filter on
       * @param FilteredList This list is filled with filtered DTRs
       */
      bool filter_dtrs_by_next_receiver(StagingProcesses NextReceiver, std::list<DTR_ptr>& FilteredList);
      
      /// Select DTRs that have just arrived from pre-, post-processor, delivery or generator.
      /**
       * These DTRs need some reaction from the scheduler. This selection is
       * actually a virtual queue of DTRs that need to be processed.
       * @param FilteredList This list is filled with filtered DTRs
       */
      bool filter_pending_dtrs(std::list<DTR_ptr>& FilteredList);

      /// Get the list of DTRs corresponding to the given job ID.
      /**
       * @param jobid Job id to filter on
       * @param FilteredList This list is filled with filtered DTRs
       */
      bool filter_dtrs_by_job(const std::string& jobid, std::list<DTR_ptr>& FilteredList);

      /// Check for requested changes in priority in filename
      /**
       * @param filename File which is checked for priority changes
       */
      void check_priority_changes(const std::string& filename);

      /// Whether another DTR has taken responsibility for this source.
      /**
       * True means the source is already being handled and the caller should
       * wait rather than check the cache itself. The owner's priority is
       * raised to the caller's if the caller's is higher, since the owner is
       * the DTR which will do the download and everything waiting is held up
       * until it does.
       *
       * This only reports, it never takes ownership - a DTR must be free to
       * check the cache without first claiming the source, otherwise DTRs
       * whose file is simply present would queue up behind each other to be
       * told so one at a time.
       * @param request DTR asking whether it may check the cache
       */
      bool cache_source_owned_by_other(DTR_ptr request);

      /// Take responsibility for a cacheable source.
      /**
       * Called once the caller's own cache check has shown that the source
       * needs handling - either it holds the cache lock and will download, or
       * it found the lock held elsewhere and will retry on everyone's behalf.
       * A source whose file was simply present never gets claimed. Does
       * nothing if another DTR already owns the source.
       * @param request DTR taking on the source
       */
      void claim_cache_source(DTR_ptr request);

      /// Give up responsibility for a source.
      /**
       * Does nothing unless the DTR is the current owner, so a DTR reaching
       * the end of its own workflow cannot release an entry belonging to
       * another DTR which is still using the cache for the same source.
       * @param request DTR giving up the source
       */
      void release_cache_source(DTR_ptr request);

      /// Returns true if there are no DTRs in the list
      bool empty();

      /// Get the list of all job IDs
      std::list<std::string> all_jobs();

      /// Return the size of the DTR list
      unsigned int size();

      /// Dump state of all current DTRs to a destination, eg file, database, url...
      /**
       * Currently only file is supported.
       * @param path Path to the file in which to dump state.
       */
      void dumpState(const std::string& path);

  };

} // namespace DataStaging

#endif /*DTRLIST_H_*/
