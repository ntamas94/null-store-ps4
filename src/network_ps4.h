#pragma once
#include <string>
bool portalNetworkInit();
bool portalNetworkFetch(const std::string&,std::string&,size_t,const std::string&);
// HTTP status of the calling thread's last portalNetworkFetch; 0 = the server gave no answer.
int portalNetworkLastStatus();
void portalNetworkTrace(const char*,...);
