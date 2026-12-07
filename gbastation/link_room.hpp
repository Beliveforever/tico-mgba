#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace linkplay {
using Bytes=std::vector<uint8_t>;
enum class Packet:uint8_t { Hello=1,Members,Start,Input,Frame,Save,Leave,Error,SaveAck };
struct Message {int peer; Packet type; Bytes data;};
struct NearbyRoom { std::string address, metadata; int latencyMs; };
class Room {
public:
    Room();
    ~Room();
    void host();
    void advertise(const std::string& metadata);
    std::vector<NearbyRoom> discover(bool refresh);
    void join(const std::string& address);
    void poll(const std::function<void(Message)>& receive);
    bool send(int peer,Packet type,const Bytes& data);
    void disconnect(int peer);
    bool connected(int peer)const;
    std::string address()const;
private:
    struct State;
    std::unique_ptr<State> state_;
};
}
