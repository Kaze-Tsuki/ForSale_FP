# Packet Definition

## Universal Settings

Each packet is 256 bytes long, defined as **UniversalPacket**

```cpp
enum class CmdType: uint8_t {
  LOGIN = 1,
  CHAT = 11,
  BID_PRICE = 12, // buy property 
  BID_PROPERTY = 13, // sell property 
  CREATE_ROOM = 21,
  ENTER_ROOM = 22,
  
};

struct UniversalPacket {

};
```
