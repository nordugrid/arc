#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <arc/FileUtils.h>
#include <arc/StringConv.h>

#include "DTRList.h"

namespace DataStaging {
  
  bool DTRList::add_dtr(DTR_ptr DTRToAdd) {
  	Lock.lock();
  	DTRs.push_back(DTRToAdd);
  	Lock.unlock();
  	
  	// Added successfully
  	return true;
  }
  
  bool DTRList::delete_dtr(DTR_ptr DTRToDelete) {
  	
  	Lock.lock();
  	DTRs.remove(DTRToDelete);
  	Lock.unlock();
  	
  	// Deleted successfully
  	return true;
  }
  
  bool DTRList::filter_dtrs_by_owner(StagingProcesses OwnerToFilter, std::list<DTR_ptr>& FilteredList){
  	std::list<DTR_ptr>::iterator it;
     
    Lock.lock();
  	for(it = DTRs.begin();it != DTRs.end(); ++it)
  	  if((*it)->get_owner() == OwnerToFilter)
  	    FilteredList.push_back(*it);
    Lock.unlock();

  	// Filtered successfully
  	return true;
  }
  
  int DTRList::number_of_dtrs_by_owner(StagingProcesses OwnerToFilter){
  	std::list<DTR_ptr>::iterator it;
    int counter = 0;
    
    Lock.lock();
  	for(it = DTRs.begin();it != DTRs.end(); ++it)
  	  if((*it)->get_owner() == OwnerToFilter)
  	    counter++;
    Lock.unlock();

  	// Filtered successfully
  	return counter;
  }
  
  bool DTRList::filter_dtrs_by_status(DTRStatus::DTRStatusType StatusToFilter, std::list<DTR_ptr>& FilteredList){
    std::vector<DTRStatus::DTRStatusType> StatusesToFilter(1, StatusToFilter);
    return filter_dtrs_by_statuses(StatusesToFilter, FilteredList);
  }

  bool DTRList::filter_dtrs_by_statuses(const std::vector<DTRStatus::DTRStatusType>& StatusesToFilter,
                                        std::list<DTR_ptr>& FilteredList){
    std::list<DTR_ptr>::iterator it;

    Lock.lock();
    for(it = DTRs.begin();it != DTRs.end(); ++it) {
      for (std::vector<DTRStatus::DTRStatusType>::const_iterator i = StatusesToFilter.begin(); i != StatusesToFilter.end(); ++i) {
        if((*it)->get_status().GetStatus() == *i) {
          FilteredList.push_back(*it);
          break;
        }
      }
    }
    Lock.unlock();

    // Filtered successfully
    return true;
  }

  bool DTRList::filter_dtrs_by_statuses(const std::vector<DTRStatus::DTRStatusType>& StatusesToFilter,
                                        std::map<DTRStatus::DTRStatusType, std::list<DTR_ptr> >& FilteredList) {
    std::list<DTR_ptr>::iterator it;

    Lock.lock();
    for(it = DTRs.begin();it != DTRs.end(); ++it) {
      for (std::vector<DTRStatus::DTRStatusType>::const_iterator i = StatusesToFilter.begin(); i != StatusesToFilter.end(); ++i) {
        if((*it)->get_status().GetStatus() == *i) {
          FilteredList[*i].push_back(*it);
          break;
        }
      }
    }
    Lock.unlock();

    // Filtered successfully
    return true;
  }

  bool DTRList::filter_dtrs_by_next_receiver(StagingProcesses NextReceiver, std::list<DTR_ptr>& FilteredList) {
  	std::list<DTR_ptr>::iterator it;
  	
  	switch(NextReceiver){
  	  case PRE_PROCESSOR: {
        Lock.lock();
        for(it = DTRs.begin();it != DTRs.end(); ++it)
  	      if((*it)->is_destined_for_pre_processor())
  	        FilteredList.push_back(*it);
  	    Lock.unlock();
  	    return true;  	  	
  	  }
  	  case POST_PROCESSOR: {
  	  	Lock.lock();
  	  	for(it = DTRs.begin();it != DTRs.end(); ++it)
  	      if((*it)->is_destined_for_post_processor())
  	        FilteredList.push_back(*it);
  	    Lock.unlock();
  	    return true;
  	  }
  	  case DELIVERY: {
  	  	Lock.lock();
  	  	for(it = DTRs.begin();it != DTRs.end(); ++it)
  	      if((*it)->is_destined_for_delivery())
  	        FilteredList.push_back(*it);
  	    Lock.unlock();
  	    return true;
  	  }
  	  default: // A strange receiver requested
  	    return false;
  	}
  }
  
  bool DTRList::filter_pending_dtrs(std::list<DTR_ptr>& FilteredList){
  	std::list<DTR_ptr>::iterator it;
  	Arc::Time now;
  	
  	Lock.lock(); 	
  	for(it = DTRs.begin();it != DTRs.end(); ++it){
  	  if( ((*it)->came_from_pre_processor() || (*it)->came_from_post_processor() ||
  	       (*it)->came_from_delivery() || (*it)->came_from_generator()) &&
  	      ((*it)->get_process_time() <= now) )
  	    FilteredList.push_back(*it);
  	}  	    
  	Lock.unlock();
  	
  	// Filtered successfully
  	return true;
  }
  
  bool DTRList::filter_dtrs_by_job(const std::string& jobid, std::list<DTR_ptr>& FilteredList) {
    std::list<DTR_ptr>::iterator it;

    Lock.lock();
    for(it = DTRs.begin();it != DTRs.end(); ++it)
      if((*it)->get_parent_job_id() == jobid)
        FilteredList.push_back(*it);
    Lock.unlock();

    // Filtered successfully
    return true;
  }

  void DTRList::check_priority_changes(const std::string& filename) {

    // Check for file with requested changes
    std::list<std::string> prio_info;
    if (!Arc::FileRead(filename, prio_info)) return;
    Arc::FileCopy(filename, std::string(filename + ".read"));
    Arc::FileDelete(filename);

    std::map<std::string, int> new_prio;
    for (std::list<std::string>::const_iterator i = prio_info.begin(); i != prio_info.end(); ++i) {
      std::list<std::string> tokens;
      Arc::tokenize(*i, tokens);
      unsigned int prio;
      if (tokens.size() == 2 && Arc::stringto(tokens.back(), prio)) {
        new_prio[tokens.front()] = prio;
      }
    }

    std::list<DTR_ptr>::iterator it;

    Lock.lock();
    for(it = DTRs.begin();it != DTRs.end(); ++it) {
      if(new_prio.find((*it)->get_id()) != new_prio.end()) {
        (*it)->set_priority(new_prio[(*it)->get_id()]);
      }
    }
    Lock.unlock();
  }

  bool DTRList::cache_source_owned_by_other(DTR_ptr request) {

    CachingLock.lock();
    std::map<std::string, DTR_ptr>::iterator i = CachingSources.find(request->get_source_str());
    // Compare the DTRs themselves rather than their ids: a DTR which failed
    // to construct has no id, and comparing ids would make every such DTR
    // look like the owner.
    if (i == CachingSources.end() || i->second == request) {
      CachingLock.unlock();
      return false;
    }

    // Someone else has it. Raise the owner's priority if this DTR's is higher,
    // since the owner is the one which will do the download and everything
    // waiting here is held up until it does. Only ever raise - the owner may
    // already be above this DTR, either from its own share or from a previous
    // boost by another waiter.
    DTR_ptr owner = i->second;
    if (owner->get_priority() < request->get_priority()) {
      owner->get_logger()->msg(Arc::INFO, "Boosting priority from %i to %i due to incoming higher priority DTR",
                               owner->get_priority(), request->get_priority());
      owner->set_priority(request->get_priority());
    }
    CachingLock.unlock();
    return true;
  }

  void DTRList::claim_cache_source(DTR_ptr request) {
    CachingLock.lock();
    std::map<std::string, DTR_ptr>::iterator i = CachingSources.find(request->get_source_str());
    if (i == CachingSources.end()) {
      CachingSources[request->get_source_str()] = request;
    }
    else if (i->second != request && request->get_cache_state() == CACHEABLE) {
      // CACHEABLE here means the caller's cache check took the cache lock:
      // the other caller only ever claims after a check found the cache
      // locked, which leaves CACHE_LOCKED set instead.
      // Holding the cache lock takes precedence over retrying for it. When
      // several DTRs check the cache at once only one of them can take the
      // lock, but a DTR which could not is back from the pre-processor a
      // moment earlier and so takes the source on first. Hand it over to the
      // DTR which is going to do the download: otherwise the others would be
      // held until a DTR which is merely watching noticed the download had
      // finished, and the priority they raise would go to a DTR which is not
      // waiting for a transfer slot. Only one DTR can hold the cache lock, so
      // there is never a question of which one this is.
      i->second = request;
    }
    // Otherwise leave the owner be: this DTR only found the cache locked, and
    // something else is already handling the source.
    CachingLock.unlock();
  }

  void DTRList::release_cache_source(DTR_ptr request) {
    CachingLock.lock();
    std::map<std::string, DTR_ptr>::iterator i = CachingSources.find(request->get_source_str());
    // Ignore DTRs which are not the owner. Many DTRs can share a source and
    // they all pass through the end of the workflow, but only the owner's
    // entry may be torn down, otherwise waiters would be released while the
    // owner is still downloading.
    if (i != CachingSources.end() && i->second == request) {
      CachingSources.erase(i);
    }
    CachingLock.unlock();
  }

  bool DTRList::empty() {
    Lock.lock();
    bool empty = DTRs.empty();
    Lock.unlock();
    return empty;
  }

  unsigned int DTRList::size() {
    Lock.lock();
    unsigned int size = DTRs.size();
    Lock.unlock();
    return size;
  }

  std::list<std::string> DTRList::all_jobs() {
    std::list<std::string> alljobs;
    std::list<DTR_ptr>::iterator it;

    Lock.lock();
    for(it = DTRs.begin();it != DTRs.end(); ++it) {
      std::list<std::string>::iterator i = alljobs.begin();
      for (; i != alljobs.end(); ++i) {
        if (*i == (*it)->get_parent_job_id())
          break;
      }
      if (i == alljobs.end())
        alljobs.push_back((*it)->get_parent_job_id());
    }
    Lock.unlock();

    return alljobs;
  }

  void DTRList::dumpState(const std::string& path) {
    // only files supported for now - simply overwrite path
    std::string data;
    Lock.lock();
    for(std::list<DTR_ptr>::iterator it = DTRs.begin();it != DTRs.end(); ++it) {
      data += (*it)->get_id() + " " +
              (*it)->get_status().str() + " " +
              Arc::tostring((*it)->get_priority()) + " " +
              (*it)->get_transfer_share();
      // add destination for recovery after crash
      if ((*it)->get_status() == DTRStatus::TRANSFERRING || (*it)->get_status() == DTRStatus::TRANSFER) {
        data += " " + (*it)->get_destination()->CurrentLocation().fullstr();
        data += " " + (*it)->get_delivery_endpoint().Host();
      }
      data += "\n";
    }
    Lock.unlock();

    Arc::FileCreate(path, data);
  }

} // namespace DataStaging
