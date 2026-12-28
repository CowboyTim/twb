#pragma once

#include <utility>

#include "bindings/wrapper.h"
#include "ipc/service_worker_messages.h"

// The clients of a service worker, as its script sees them: Clients, Client and WindowClient. A client is one page,
// frame or shared worker of the origin, as the browser has told the service worker of it (ClientInfo).
namespace twb::bindings {

// A Client. Its interface is in the IDL file idl/service_worker_clients.idl.
class ClientObject : public Wrapper {
 public:
  ClientObject(js::Shape* shape, Id i, ipc::ClientInfo client) : Wrapper(shape, i), info(std::move(client)) {}
  ipc::ClientInfo info;
};

// A WindowClient: a client that is a window (ClientKind::Window).
class WindowClientObject final : public ClientObject {
 public:
  using ClientObject::ClientObject;
};

}  // namespace twb::bindings
