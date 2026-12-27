#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "bindings/wrapper.h"

// Messages from one script to another, and the ports of a MessageChannel. The other
// one may be in a page of another origin or in a worker, with an engine of its own and
// perhaps on another thread.
namespace twb::bindings {

struct CanvasBuffer;
struct CanvasLink;
class MessagePort;
class World;
struct PortEnd;

// The copy of a value on its way, as bytes that clone.cc understands, and what has
// been handed over with it.
struct Message {
  // Nothing in it for what is copied anyway, such as an ArrayBuffer.
  struct Given {
    std::shared_ptr<PortEnd> port;
    std::shared_ptr<CanvasBuffer> canvas;
    std::shared_ptr<const CanvasLink> link;  // where the canvas is shown
    // Streams stay where they are. What is done with the new one goes through ports.
    std::shared_ptr<PortEnd> readable, writable;
  };
  std::string bytes;
  std::vector<Given> given;
  std::vector<Content> contents = {};  // of files and blobs, which may be large
};

// One end of a channel. It belongs to the object that scripts have, or to the message
// that brings it to another window. Once nobody has it, the channel is closed.
struct PortEnd {
  ~PortEnd();
  std::weak_ptr<PortEnd> other;  // stays the same
  // The rest only with the lock of messages.cc, as either thread may look at it.
  std::deque<Message> waiting;   // for this end
  bool isStarted = false;
  MessagePort* object = nullptr;  // only its own thread may follow this
  const World* world = nullptr;   // that of the object
  std::thread::id thread;
  std::function<void(std::function<void()>)> post;  // runs something there
  // For a port whose other end is in another process (renderer/remote_ports.h): what is sent to this end goes
  // to `forward` instead, on the thread of the sender.
  std::function<void(Message)> forward;
  // Runs once nobody has this end any more. Only to post something: it may run on any thread, inside a lock.
  std::function<void()> onRelease;
};
std::pair<std::shared_ptr<PortEnd>, std::shared_ptr<PortEnd>> makeChannel();
// Puts a message where the other end finds it. Whatever is on its way to a port that is forwarded goes there.
void sendTo(const std::shared_ptr<PortEnd>& to, Message m);
// Makes `end` forwarded, as above. What was waiting for it is returned, to be sent there first.
std::deque<Message> forwardTo(const std::shared_ptr<PortEnd>& end, std::function<void(Message)> forward);
// Sets what runs once nobody has `end` any more.
void onRelease(const std::shared_ptr<PortEnd>& end, std::function<void()> task);

// Gets what arrives at a port instead of scripts.
class PortListener : public js::Cell {
 public:
  PortListener() : Cell(js::CellKind::Other) {}
  virtual void receive(Context& c, js::Value message) = 0;
  virtual void receiveBroken(Context& c) = 0;
};

class MessagePort final : public EventTarget {
 public:
  MessagePort(js::Shape* shape, Id i, Context& c, std::shared_ptr<PortEnd> e);
  ~MessagePort() override;
  void trace(js::Tracer& t) override;

  // Takes the end away from it, for another window.
  std::shared_ptr<PortEnd> release();
  // Whether something can still arrive that no object of this engine leads to.
  bool isAwaited() const;
  void start();
  void stop();  // until it is started again
  // Delivers the next message, soon.
  void deliverSoon();
  void deliver();
  // Sends a copy. Throws if there cannot be one.
  void send(js::Value message);

  Context& context;
  PortListener* listener = nullptr;
  EventTarget* target = nullptr;  // who gets the events, if not the port itself
  std::shared_ptr<PortEnd> end;   // null after it has been closed or handed over

 private:
  std::shared_ptr<std::set<MessagePort*>> all_;  // of the context
};

class MessageChannel final : public Wrapper {
 public:
  using Wrapper::Wrapper;
  void trace(js::Tracer& t) override;
  MessagePort *port1 = nullptr, *port2 = nullptr;
};

std::pair<MessagePort*, MessagePort*> makePorts(Context& c);

// What all windows of one origin can hear that know its name, in other tabs too.
class BroadcastChannel final : public EventTarget {
 public:
  BroadcastChannel(js::Shape* shape, Id i, Context& c, std::string n);
  ~BroadcastChannel() override;
  void close();

  Context& context;
  const std::string name;
  bool isClosed = false;

 private:
  std::shared_ptr<std::vector<BroadcastChannel*>> all_;  // of the World
};

// The list `transfer` of what is handed over, from an argument: the list itself or a
// dictionary with it. Throws.
bool readTransfer(Context& c, js::Value v, js::ValueList& out);
// Copies the value, and takes from the script what it hands over. Throws a DataCloneError
// for what cannot be copied, and then takes nothing.
bool pack(Context& c, js::Value v, const js::ValueList& transfer, Message& out, bool isForOthers = false);
// The other way. The new ports go to `ports`, if that is asked for.
js::Value unpack(Context& c, Message m, js::ValueList* ports = nullptr);
// Sends the event for a message, or the one for a message that cannot be read.
void deliverMessage(Context& c, EventTarget& target, Message m, const std::string& origin, js::Value source);

}  // namespace twb::bindings
