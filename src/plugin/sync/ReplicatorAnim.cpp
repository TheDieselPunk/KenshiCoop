// ReplicatorAnim.cpp - the animation mirror (after ArchKenshiCoop fix27).
//
// Before this a copy got a position, a heading and (in a fight) an attack order,
// and its own engine chose what to PLAY. Two engines never choose alike: on the
// join a monster swung when it did not, limped in bursts, stood while it was hit
// ("I cannot tell what they are doing in a fight", field report 2026-11-22).
//
// The owner of a body samples the skeletal animation states it is really
// playing - the engine's numeric ids, weight, time position - and streams them
// change-gated at ~5 Hz. A receiver makes its copy play exactly those, every
// frame, advancing the time positions itself between rows, and switches off
// whatever its own engine enabled meanwhile.
//
// Owner state: animSent_ (owner side), animRecv_ (copy side). Main thread only.

#include "Replicator.h"
#include "ReplicatorUtil.h"

namespace coop {

void Replicator::publishAnims(GameWorld* gw, NetLink& net, u32 ownerId) {
    if (!(animSync_ || syncedFights_) || !gw) return;
    const unsigned long now = nowMs();
    if (now - animSampleMs_ < 200) return;
    animSampleMs_ = now;

    AnimPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = (u8)PKT_ANIM; pkt.ownerId = ownerId;
    unsigned int bodies = 0;
    for (std::map<Key, HostBody>::iterator it = hostBody_.begin();
         it != hostBody_.end() && bodies < 160; ++it) {
        if (now - it->second.seenMs > 1500) continue; // no longer streamed
        const Key& k = it->first;
        Character* c = engine::resolveCharByHand(k.i, k.s, k.t, k.c, k.cs);
        if (!c) continue;
        if (!animSync_) {
            // Synced fights only: world NPCs while they fight. When one stops, a
            // row with no states hands its copy back to that client's engine.
            if (ownHands_.find(k) != ownHands_.end()) continue;
            AnimSent& f = animSent_[k];
            engine::CombatRead cr;
            if (engine::readCombat(c, &cr) && (cr.inCombat || cr.modeActive)) f.fightMs = now;
            if (f.fightMs == 0) continue;
            if (now - f.fightMs > 1000) {
                f = AnimSent();
                AnimRowWire& e = pkt.rows[pkt.count]; // zeroed: n = 0
                e.hand[0] = k.t; e.hand[1] = k.c; e.hand[2] = k.cs; e.hand[3] = k.i; e.hand[4] = k.s;
                if (++pkt.count == ANIM_ROWS_MAX) {
                    net.queueAnim(pkt);
                    memset(&pkt, 0, sizeof(pkt));
                    pkt.type = (u8)PKT_ANIM; pkt.ownerId = ownerId;
                }
                continue;
            }
        }
        engine::AnimIdState st[16];
        unsigned int n = engine::readAnimIds(c, st, 16);
        for (unsigned int a = 0; a < n; ) // the wire id is one byte
            if (st[a].id > 255) st[a] = st[--n]; else ++a;
        if (n == 0) continue;
        ++bodies;
        // Per-state rate from the previous sample of this body (every sample,
        // sent or not): time moved / wall time. A step back is a loop wrap or a
        // restart - keep the rate we had.
        AnimSent& sent = animSent_[k];
        float rate[16];
        {
            const float dts = sent.pms != 0 ? (float)(now - sent.pms) / 1000.0f : 0.0f;
            for (unsigned int a = 0; a < n; ++a) {
                rate[a] = 0.0f;
                for (unsigned int b = 0; b < sent.pn; ++b) {
                    if (sent.pid[b] != st[a].id) continue;
                    const float d = st[a].time - sent.pt[b];
                    if (dts > 0.05f && dts < 1.0f && d >= 0.0f) rate[a] = d / dts;
                    else rate[a] = sent.prate[b];
                    break;
                }
                if (rate[a] > 8.0f) rate[a] = 8.0f;
            }
            sent.pn = n; sent.pms = now;
            for (unsigned int a = 0; a < n; ++a) {
                sent.pid[a] = st[a].id; sent.pt[a] = st[a].time; sent.prate[a] = rate[a];
            }
        }
        // strongest ANIM_STATES_MAX states
        for (unsigned int a = 0; a + 1 < n; ++a)
            for (unsigned int b = a + 1; b < n; ++b)
                if (st[b].weight > st[a].weight) {
                    engine::AnimIdState t = st[a]; st[a] = st[b]; st[b] = t;
                    float tr = rate[a]; rate[a] = rate[b]; rate[b] = tr;
                }
        if (n > ANIM_STATES_MAX) n = ANIM_STATES_MAX;
        // Change gate: the SET and its weights. Time alone advancing is not a
        // change (the receiver advances it), so a body in a steady loop costs
        // one row a second.
        unsigned int sig = 2166136261u;
        for (unsigned int a = 0; a < n; ++a) {
            sig = (sig ^ st[a].id) * 16777619u;
            sig = (sig ^ (unsigned int)(st[a].weight * 8.0f)) * 16777619u;
            sig = (sig ^ (rate[a] > 0.02f ? 1u : 0u)) * 16777619u; // started / stopped moving
        }
        if (sent.sig == sig && now - sent.ms < 1000) continue;
        sent.sig = sig; sent.ms = now;
        AnimRowWire& r = pkt.rows[pkt.count];
        r.hand[0] = k.t; r.hand[1] = k.c; r.hand[2] = k.cs; r.hand[3] = k.i; r.hand[4] = k.s;
        r.n = (u8)n;
        for (unsigned int a = 0; a < n; ++a) {
            r.st[a].id = (u8)st[a].id;
            float w = st[a].weight; if (w > 1.0f) w = 1.0f; if (w < 0.0f) w = 0.0f;
            r.st[a].weight = (u8)(w * 255.0f + 0.5f);
            float tm = st[a].time * 1000.0f; if (tm < 0.0f) tm = 0.0f; if (tm > 65000.0f) tm = 65000.0f;
            r.st[a].timeMs = (u16)tm;
            float rr = rate[a] * 30.0f; if (rr > 255.0f) rr = 255.0f;
            r.st[a].rate = (u8)(rr + 0.5f);
        }
        ++animRowsOut_;
        if (++pkt.count == ANIM_ROWS_MAX) {
            net.queueAnim(pkt);
            memset(&pkt, 0, sizeof(pkt));
            pkt.type = (u8)PKT_ANIM; pkt.ownerId = ownerId;
        }
    }
    if (pkt.count != 0) net.queueAnim(pkt);
    if (animSent_.size() > 2048) animSent_.clear();
}

void Replicator::applyAnims(GameWorld* gw, Inbound& in) {
    std::deque<InboundAnim> got;
    in.drainAnims(got);
    if (!(animSync_ || syncedFights_) || !gw) return;
    const unsigned long now = nowMs();
    for (std::deque<InboundAnim>::iterator it = got.begin(); it != got.end(); ++it) {
        const AnimPacket& p = it->pkt;
        for (unsigned int ri = 0; ri < p.count && ri < ANIM_ROWS_MAX; ++ri) {
            const AnimRowWire& r = p.rows[ri];
            Key k; k.t = r.hand[0]; k.c = r.hand[1]; k.cs = r.hand[2]; k.i = r.hand[3]; k.s = r.hand[4];
            if (ownHands_.find(k) != ownHands_.end()) continue; // never our own body
            std::map<Key, HostBody>::const_iterator hb = hostBody_.find(k);
            if (hb != hostBody_.end() && now - hb->second.seenMs <= 1500) continue; // nor one we stream
            if (r.n == 0) { animRecv_.erase(k); continue; } // released: the engine's again
            AnimRecv& a = animRecv_[k];
            a.n = r.n > ANIM_STATES_MAX ? ANIM_STATES_MAX : r.n;
            for (unsigned int s = 0; s < a.n; ++s) {
                a.id[s] = r.st[s].id;
                a.w[s]  = (float)r.st[s].weight / 255.0f;
                a.t[s]  = (float)r.st[s].timeMs / 1000.0f;
                a.rate[s] = (float)r.st[s].rate / 30.0f;
            }
            a.recvMs = now; a.tickMs = now;
            ++animRowsIn_;
        }
    }
    // Every tick: each mirrored copy plays its owner's set, time advanced here.
    for (std::map<Key, AnimRecv>::iterator it = animRecv_.begin(); it != animRecv_.end(); ) {
        AnimRecv& a = it->second;
        if (now - a.recvMs > 2500) { animRecv_.erase(it++); continue; } // owner went quiet: engine's again
        const Key& k = it->first;
        if (ownHands_.find(k) != ownHands_.end()) { animRecv_.erase(it++); continue; }
        std::map<Key, Driven>::const_iterator dv = targets_.find(k);
        if (dv != targets_.end() && dv->second.fightsUs) { ++it; continue; } // its swings land our damage
        Character* c = bodyForKey(k, 0, 0);
        if (!c) { ++animNoBody_; ++it; continue; }
        float dt = (float)(now - a.tickMs) / 1000.0f;
        if (dt > 0.25f) dt = 0.25f;
        a.tickMs = now;
        engine::AnimIdState st[ANIM_STATES_MAX];
        for (unsigned int s = 0; s < a.n; ++s) {
            a.t[s] += dt * a.rate[s]; // the owner's own measured pace (game speed included)
            st[s].id = a.id[s]; st[s].weight = a.w[s]; st[s].time = a.t[s];
        }
        unsigned int foreign = 0;
        int rc = engine::applyAnimSet(c, st, a.n, &foreign);
        if (rc >= 0) { ++animApplied_; animForeign_ += foreign; }
        ++it;
    }
    if (now - animLogMs_ >= 5000) {
        animLogMs_ = now;
        if (animRowsOut_ || animRowsIn_ || animApplied_) {
            char b[200];
            _snprintf(b, sizeof(b) - 1,
                      "[anim] out=%u in=%u mirrored=%u applies=%u foreign=%u noBody=%u",
                      animRowsOut_, animRowsIn_, (unsigned)animRecv_.size(), animApplied_,
                      animForeign_, animNoBody_);
            b[sizeof(b) - 1] = 0; coop::logLine(b);
        }
        animRowsOut_ = animRowsIn_ = animApplied_ = animForeign_ = animNoBody_ = 0;
    }
}

} // namespace coop
