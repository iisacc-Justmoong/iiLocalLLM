// Check a consumer that reads Windows RPC declarations before the module API.
#ifdef _WIN32
#include <windows.h>
#include <rpc.h>
#ifndef __RPC_H__
#error Windows RPC declarations were shadowed by an SDK header
#endif
#endif
#include <iiLocalLLM>
#include <iiLocalLLM/Rpc.h>

void windowsFirstUsesModuleRpc(iiLocalLLM::RpcHandler *handler) { (void)handler; }
