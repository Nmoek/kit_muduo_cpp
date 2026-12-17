#ifndef __KIT_HTTP_RESPONSE_SENDER_H__
#define __KIT_HTTP_RESPONSE_SENDER_H__
#include "net/call_backs.h"
namespace kit_muduo::http {
void SendFiniteHttpResponse(TcpConnectionPtr connection,HttpContextPtr context,bool close_after_send);
}
#endif
