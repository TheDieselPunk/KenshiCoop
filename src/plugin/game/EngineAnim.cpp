// EngineAnim.cpp - reading and mirroring a body's skeletal animation.
//
// Kenshi's own AnimationClass has no usable interface in KenshiLib, but the
// rendered body is an Ogre entity whose animation states are plain Ogre: name,
// time position, weight, enabled. That is everything a peer needs to show the
// same motion instead of running its own.
//
// Owner state: none. Main thread only; every engine touch is SEH-guarded.

#include "EngineInternal.h"
#include "Engine.h"

#include <kenshi/Appearance.h>
#include <ogre/OgreEntity.h>
#include <ogre/OgreAnimationState.h>

#include <cmath>
#include <cstring>

namespace coop {
namespace engine {

// Kenshi's Ogre keys animation states by an unsigned id, not by name, so the
// name-taking header methods do not exist in the game's OgreMain. The id-taking
// iterator is reached by its exported name; the full set is walked through the
// std::map the set owns (MSVC 2010 x64 node: left, parent, right, key, value,
// colour, isnil).
struct AnimMapIt { void* begin; void* cur; void* end; void* spare[2]; }; // Ogre IteratorWrapper: begin, current, end
typedef AnimMapIt* (*SetIterFn)(Ogre::AnimationStateSet*, AnimMapIt*);
static SetIterFn g_setIter = 0;
static void animResolve() {
    static bool done = false;
    if (done) return;
    done = true;
    HMODULE m = GetModuleHandleA("OgreMain_x64.dll");
    if (!m) return;
    g_setIter = (SetIterFn)GetProcAddress(m, "?getAnimationStateIterator@AnimationStateSet@Ogre@@QEAA?AV?$MapIterator@V?$map@IPEAVAnimationState@Ogre@@U?$less@I@std@@V?$STLAllocator@U?$pair@$$CBIPEAVAnimationState@Ogre@@@std@@V?$CategorisedAllocPolicy@$0A@@Ogre@@@2@@std@@@2@XZ");
}
struct AnimNode { AnimNode* left; AnimNode* parent; AnimNode* right; unsigned int key; unsigned int pad; Ogre::AnimationState* val; char color; char isnil; };
static AnimNode* animNext(AnimNode* n) {
    if (!n->right->isnil) { n = n->right; while (!n->left->isnil) n = n->left; return n; }
    AnimNode* p = n->parent;
    while (!p->isnil && n == p->right) { n = p; p = p->parent; }
    return p;
}

unsigned int readAnimIds(Character* c, AnimIdState* out, unsigned int maxOut) {
    if (!c || !out || maxOut == 0) return 0;
    animResolve();
    if (!g_setIter) return 0;
    unsigned int n = 0;
    __try {
        AppearanceBase* ap = c->getAppearance();
        Ogre::Entity* body = ap ? ap->getBody() : 0;
        Ogre::AnimationStateSet* set = body ? body->getAllAnimationStates() : 0;
        if (!set) return 0;
        AnimMapIt it; memset(&it, 0, sizeof(it));
        g_setIter(set, &it);
        AnimNode* cur = (AnimNode*)it.cur; AnimNode* end = (AnimNode*)it.end;
        for (unsigned int guard = 0; cur && cur != end && guard < 2000; ++guard) {
            Ogre::AnimationState* st = cur->val;
            if (st && st->getEnabled() && n < maxOut) {
                float w = st->getWeight();
                if (w > 0.02f) {
                    out[n].id = cur->key;
                    out[n].time = st->getTimePosition();
                    out[n].weight = w;
                    ++n;
                }
            }
            cur = animNext(cur);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return n; }
    return n;
}

int applyAnimSet(Character* c, const AnimIdState* in, unsigned int n, unsigned int* foreign) {
    if (foreign) *foreign = 0;
    if (!c || (!in && n != 0)) return -1;
    animResolve();
    if (!g_setIter) return -1;
    int set_ = 0;
    __try {
        AppearanceBase* ap = c->getAppearance();
        Ogre::Entity* body = ap ? ap->getBody() : 0;
        Ogre::AnimationStateSet* set = body ? body->getAllAnimationStates() : 0;
        if (!set) return -1;
        AnimMapIt it; memset(&it, 0, sizeof(it));
        g_setIter(set, &it);
        AnimNode* cur = (AnimNode*)it.cur; AnimNode* end = (AnimNode*)it.end;
        for (unsigned int guard = 0; cur && cur != end && guard < 2000; ++guard) {
            Ogre::AnimationState* st = cur->val;
            if (st) {
                const AnimIdState* want = 0;
                for (unsigned int i = 0; i < n; ++i) if (in[i].id == cur->key) { want = &in[i]; break; }
                if (want) {
                    float len = st->getLength();
                    float t = want->time;
                    if (len > 0.0001f) {
                        if (st->getLoop()) t = std::fmod(t, len);
                        else if (t > len) t = len;
                    }
                    if (!st->getEnabled()) st->setEnabled(true);
                    st->setWeight(want->weight);
                    st->setTimePosition(t);
                    ++set_;
                } else if (st->getEnabled()) {
                    st->setEnabled(false);
                    if (foreign) ++*foreign;
                }
            }
            cur = animNext(cur);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return set_; }
    return set_;
}

} // namespace engine
} // namespace coop
