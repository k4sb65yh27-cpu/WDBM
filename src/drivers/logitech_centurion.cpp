// Logitech G PRO X 2 LIGHTSPEED headset (dongle 046D:0AF7). It does not speak HID++ to the host:
// the dongle exposes Logitech's "Centurion" protocol, 64-byte reports with id 0x51 on the vendor
// collection FFA0:0001 (interface 3). Ported from HeadsetControl 4.3.0 (GPL-3.0,
// lib/devices/protocols/logitech_centurion_protocol.hpp and lib/devices/logitech_gpro_x2_lightspeed.hpp).
// Read-only: only feature lookups and the battery getter are sent, never a setter.
//
// Frame:   [51][len = payload size + 1][flags 00][payload ...]
// Direct request to the dongle:  payload = [feature index][function | sw id][params]
//   Root (index 0) function 0 = getFeature(id hi, id lo) -> [index, type, version]
// Bridged request to the headset: payload = [bridge index][0x10 | sw id][size hi][size lo][sub message]
//   sub message = [00][sub feature index][function | sw id][params]
//   the dongle first acknowledges (function 1, our sw id), then relays the headset's answer with
//   sw id 0: [bridge][0x10][..][..][00][sub feature index][..][params ...]
// Battery: sub feature 0x0104 (CenturionBatterySoc), function 0 -> [level %][..][state], state 1 or 2
// = charging. Headsets without that feature answer the older 0x51 0x08 battery command instead.
// Headset off: the dongle rejects the bridged request ([FF][bridge][0x11]..) or sends a connection
// event ([bridge][00][..][connected = 0]).
#include "drivers.h"

#include <map>

namespace {

constexpr USHORT kPid = 0x0AF7;
constexpr BYTE kReport = 0x51;
constexpr BYTE kSw = 0x01;  // HeadsetControl's software id; G HUB uses another one
constexpr BYTE kBridgeFn = 0x10;
constexpr int kReadMs = 500;
constexpr int kAttempts = 8;

enum class Res { Ok, NotSupported, Offline, Fail };

struct Session {
    HidDev& d;
    BYTE bridge = 0;

    std::vector<BYTE> Frame(const std::vector<BYTE>& payload) const {
        std::vector<BYTE> f(64, 0);
        f[0] = kReport;
        f[1] = (BYTE)(payload.size() + 1);
        for (size_t i = 0; i < payload.size() && i + 3 < f.size(); i++) f[i + 3] = payload[i];
        return f;
    }

    // Payload of a reply frame (the bytes after the length and flags bytes), empty if malformed.
    static std::vector<BYTE> Payload(const std::vector<BYTE>& r) {
        if (r.size() < 4 || r[0] != kReport) return {};
        size_t len = r[1];
        if (len <= 1 || len + 2 > r.size()) return {};
        return std::vector<BYTE>(r.begin() + 3, r.begin() + 2 + len);
    }

    bool IsDisconnectEvent(const std::vector<BYTE>& p) const {
        return bridge && p.size() >= 4 && p[0] == bridge && p[1] == 0x00 && p[3] == 0x00;
    }

    // Request to the dongle itself; `out` = parameters of the reply.
    Res Direct(BYTE index, BYTE fn, std::initializer_list<BYTE> params, std::vector<BYTE>& out, bool matchFn = false) {
        std::vector<BYTE> p{ index, (BYTE)((fn & 0xF0) | kSw) };
        p.insert(p.end(), params.begin(), params.end());
        d.Flush();
        if (!d.Write(Frame(p))) return Res::Fail;
        for (int i = 0; i < kAttempts; i++) {
            std::vector<BYTE> r;
            if (d.Read(r, kReadMs) < 4) return Res::Fail;
            auto rp = Payload(r);
            if (rp.size() < 2) continue;
            if (IsDisconnectEvent(rp)) return Res::Offline;
            if (rp[0] != index || (matchFn && rp[1] != (BYTE)((fn & 0xF0) | kSw))) continue;
            out.assign(rp.begin() + 2, rp.end());
            return Res::Ok;
        }
        return Res::Fail;
    }

    // The dongle's own view of the headset: bridge function 0 counts connected headsets in params 2-3.
    Res ProbeOffline() {
        std::vector<BYTE> st;
        if (Direct(bridge, 0x00, {}, st, true) == Res::Ok && st.size() >= 4 && st[2] == 0 && st[3] == 0) return Res::Offline;
        return Res::Fail;
    }

    // Request relayed to the headset; `out` = parameters of the headset's reply.
    Res Bridged(BYTE sub, BYTE fn, std::initializer_list<BYTE> params, std::vector<BYTE>& out) {
        std::vector<BYTE> msg{ 0x00, sub, (BYTE)((fn & 0xF0) | kSw) };
        msg.insert(msg.end(), params.begin(), params.end());
        std::vector<BYTE> p{ bridge, (BYTE)(kBridgeFn | kSw), 0x00, (BYTE)msg.size() };
        p.insert(p.end(), msg.begin(), msg.end());
        d.Flush();
        if (!d.Write(Frame(p))) return Res::Fail;
        bool acked = false;
        for (int i = 0; i < kAttempts; i++) {
            std::vector<BYTE> r;
            if (d.Read(r, kReadMs) < 4) return acked ? ProbeOffline() : Res::Fail;
            auto rp = Payload(r);
            if (rp.size() >= 4 && rp[0] == 0xFF && rp[1] == bridge && rp[2] == (BYTE)(kBridgeFn | kSw))
                return ProbeOffline();  // rejected before the acknowledgement: usually no headset
            if (rp.size() < 2 || rp[0] != bridge) continue;
            if (IsDisconnectEvent(rp)) return Res::Offline;
            if (rp[1] == 0x00) continue;  // connection event: headset just came on
            if ((rp[1] >> 4) != (kBridgeFn >> 4)) continue;
            if ((rp[1] & 0x0F) == kSw) { acked = true; continue; }
            if ((rp[1] & 0x0F) != 0x00 || rp.size() < 7 || rp[4] != 0x00) continue;
            if (rp[5] == 0xFF) {
                if (rp[6] == sub) return Res::Fail;  // the headset refused the request
                continue;
            }
            if (rp[5] != sub) continue;
            out.assign(rp.begin() + 7, rp.end());
            return Res::Ok;
        }
        return acked ? ProbeOffline() : Res::Fail;
    }
};

// Older firmware: [51 08 00 03 1A 00 03 00 04 0A] -> [51 0B .. .. .. .. .. .. 04 .. level .. state].
Res LegacyBattery(HidDev& d, DeviceStatus& s) {
    std::vector<BYTE> req(64, 0);
    req[0] = kReport; req[1] = 0x08; req[3] = 0x03; req[4] = 0x1A; req[6] = 0x03; req[8] = 0x04; req[9] = 0x0A;
    d.Flush();
    if (!d.Write(req)) return Res::Fail;
    for (int i = 0; i < 4; i++) {
        std::vector<BYTE> r;
        if (d.Read(r, kReadMs) < 13 || r[0] != kReport) return Res::Fail;
        if (r[1] == 0x05 && r[6] == 0x00) return Res::Offline;  // power-off event
        if (r[1] != 0x0B || r[8] != 0x04) continue;              // ack or power event
        if (r[10] > 100) return Res::Fail;
        s.percent = r[10];
        s.charging = r[12] == 0x02;
        return Res::Ok;
    }
    return Res::Fail;
}

// Feature indexes per dongle path: looked up once, they do not move while the dongle stays plugged in.
struct Indexes { BYTE bridge = 0, battery = 0; bool legacy = false; };
std::map<std::wstring, Indexes> g_cache;

Res ReadBattery(HidDev& d, const std::wstring& path, DeviceStatus& s) {
    Session ss{ d };
    Indexes ix;
    auto it = g_cache.find(path);
    if (it != g_cache.end()) ix = it->second;
    if (!ix.bridge) {
        std::vector<BYTE> r;
        Res res = ss.Direct(0x00, 0x00, { 0x00, 0x03 }, r);  // Root.getFeature(CenturionBridge 0x0003)
        if (res != Res::Ok) return res;
        if (r.empty() || r[0] == 0) return Res::NotSupported;
        ix.bridge = r[0];
    }
    ss.bridge = ix.bridge;
    if (!ix.battery && !ix.legacy) {
        std::vector<BYTE> r;
        Res res = ss.Bridged(0x00, 0x00, { 0x01, 0x04 }, r);  // headset Root.getFeature(BatterySoc 0x0104)
        if (res != Res::Ok) return res;
        if (r.empty() || r[0] == 0) ix.legacy = true;
        else ix.battery = r[0];
    }
    g_cache[path] = ix;
    if (ix.legacy) return LegacyBattery(d, s);
    std::vector<BYTE> r;
    Res res = ss.Bridged(ix.battery, 0x00, {}, r);
    if (res != Res::Ok) return res;
    if (r.empty() || r[0] > 100) return Res::Fail;
    s.percent = r[0];
    s.charging = r.size() >= 3 && (r[2] == 1 || r[2] == 2);
    return Res::Ok;
}

}  // namespace

void PollLogitechCenturion(PollContext& ctx) {
    for (auto [vid, pid] : ctx.Products(0x046D)) {
        if (pid != kPid) continue;
        for (const HidColl* c : ctx.Find(vid, pid, [](const HidColl& c) {
                 return c.page() == 0xFFA0 && c.usage() == 0x0001 && c.outLen() >= 64 && c.inLen() >= 64;
             })) {
            HidDev d;
            if (!d.Open(*c)) continue;
            DeviceStatus s;
            Res res = ReadBattery(d, c->path, s);
            if (res == Res::Fail || res == Res::NotSupported) {
                g_cache.erase(c->path);  // look the indexes up again next time
                continue;
            }
            if (res == Res::Offline) {
                ctx.Claim(vid, pid);  // dongle without its headset: keep the last reading, dimmed
                break;
            }
            s.key = L"centurion:" + Hex4(vid) + L":" + Hex4(pid);
            s.name = L"Logitech G PRO X 2 LIGHTSPEED";
            s.kind = DeviceKind::Headset;
            s.via = L"2.4 GHz receiver";
            s.graceSec = 1800;
            ctx.Add(s, vid, pid);
            break;
        }
    }
}
