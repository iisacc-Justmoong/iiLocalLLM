// Check the reverse include order, including the extensionless SDK entrypoint.
#include <iiLocalLLM>
#include <iiLocalLLM/Rpc.h>
#ifdef _WIN32
#include <windows.h>
#include <rpc.h>
#ifndef __RPC_H__
#error Windows RPC declarations were shadowed by an SDK header
#endif
#endif

void moduleFirstUsesModuleRpc(iiLocalLLM::RpcHandler *handler) { (void)handler; }
