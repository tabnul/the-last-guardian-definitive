// SPDX-License-Identifier: GPL-2.0-or-later
// The plug-in point around draws and dispatches: who is called, in which order, and what a "leave the draw out" does.
#include <array>
#include <cassert>
#include <cstdio>
#include <string>
#include <utility>

#include "arico/vk/pass_listener.h"

using namespace Core::Vk;

namespace {
std::string calls;

struct Noting : PassListener {
    using PassListener::PassListener;
    bool replaces{};
    u64 wanted_ps{};
    void Note(const char* what) const { calls += std::string{name} + what + " "; }

    bool WantsDraw(u64, u64 ps_hash) override {
        Note("?");
        return ps_hash == wanted_ps;
    }
    bool OnBeforeDraw(const PassContext&) override {
        Note("<");
        return replaces;
    }
    bool OnDrawInPass(const PassContext&) override {
        Note("=");
        return replaces;
    }
    void OnAfterDraw(const PassContext&) override { Note(">"); }
    void OnQueueDispatch(u64, DispatchNotes&) override { Note("q"); }
    void OnBeforeDispatch(vk::CommandBuffer, u64, const DispatchNotes&) override { Note("d"); }
};

std::string Taken() { return std::exchange(calls, {}); }

void EmptyList() {
    assert(!AnyPassListener());
    assert(!WantsDraw(1, 2) && !SeesDraw(1, 2));
    assert(!BeforeDraw({}));
    assert(!DrawInPass({}));
    AfterDraw({});
    DispatchNotes notes;
    QueueDispatch(3, notes);
    BeforeDispatch({}, 3, notes);
    PassListener silent{"silent", 0}; // overrides nothing: is called, and changes nothing
    assert(Register(silent) && AnyPassListener());
    assert(!WantsDraw(1, 2) && !SeesDraw(1, 2) && !BeforeDraw({}) && !DrawInPass({}));
    Unregister(silent);
    assert(!AnyPassListener());
}

/// A listener can watch more shaders than it wants recorded by themselves; without a word about it these are the same
void Seen() {
    struct Watcher : PassListener {
        Watcher() : PassListener{"watcher", 0} {}
        bool WantsDraw(u64, u64 ps_hash) override { return ps_hash == 7; }
        bool SeesDraw(u64, u64 ps_hash) override { return ps_hash == 7 || ps_hash == 8; }
    } watcher;
    Noting plain{"plain", 1};
    plain.wanted_ps = 9;
    assert(Register(watcher) && Register(plain));
    assert(WantsDraw(0, 7) && !WantsDraw(0, 8) && WantsDraw(0, 9));
    assert(SeesDraw(0, 7) && SeesDraw(0, 8) && SeesDraw(0, 9) && !SeesDraw(0, 10));
    Unregister(watcher), Unregister(plain);
    (void)Taken();
}

void Order() {
    Noting late{"late", 9}, b{"b", 5}, a{"a", 5}, early{"early", -1};
    const std::array<std::array<Noting*, 4>, 3> orders{{{&late, &b, &a, &early}, {&a, &b, &early, &late}, {&b, &early, &late, &a}}};
    for (const auto& order : orders) {
        for (Noting* listener : order) {
            assert(Register(*listener));
        }
        AfterDraw({});
        assert(Taken() == "early> a> b> late> ");
        DispatchNotes notes;
        QueueDispatch(1, notes);
        assert(Taken() == "earlyq aq bq lateq ");
        BeforeDispatch({}, 1, notes);
        assert(Taken() == "earlyd ad bd lated ");
        for (Noting* listener : order) {
            Unregister(*listener);
        }
    }
}

void NamesAndUnregister() {
    Noting a{"a", 1}, same_name{"a", 2}, b{"b", 1}, stranger{"stranger", 1};
    assert(Register(a) && Register(b));
    assert(!Register(a) && !Register(same_name));
    AfterDraw({});
    assert(Taken() == "a> b> ");
    Unregister(stranger);
    Unregister(same_name);
    AfterDraw({});
    assert(Taken() == "a> b> ");
    Unregister(a);
    assert(AnyPassListener());
    AfterDraw({});
    assert(Taken() == "b> ");
    assert(Register(same_name)); // the name is free again
    AfterDraw({});
    assert(Taken() == "b> a> ");
    Unregister(b);
    Unregister(same_name);
    assert(!AnyPassListener());
}

/// One listener that says so is enough, and the others are still called, whichever says it
void LeaveOut() {
    Noting a{"a", 1}, b{"b", 2}, c{"c", 3};
    assert(Register(a) && Register(b) && Register(c));
    assert(!BeforeDraw({}) && Taken() == "a< b< c< ");
    assert(!DrawInPass({}) && Taken() == "a= b= c= ");
    for (Noting* listener : {&a, &b, &c}) {
        listener->replaces = true;
        assert(BeforeDraw({}) && Taken() == "a< b< c< ");
        assert(DrawInPass({}) && Taken() == "a= b= c= ");
        listener->replaces = false;
    }
    a.replaces = c.replaces = true;
    assert(BeforeDraw({}) && Taken() == "a< b< c< ");
    a.wanted_ps = 7;
    b.wanted_ps = 8;
    c.wanted_ps = 9;
    assert(WantsDraw(0, 7) && WantsDraw(0, 8) && WantsDraw(0, 9) && !WantsDraw(7, 1));
    (void)Taken();
    for (Noting* listener : {&a, &b, &c}) {
        Unregister(*listener);
    }
}

void DrawContext() {
    struct : PassListener {
        using PassListener::PassListener;
        const PassContext* seen{};
        bool OnBeforeDraw(const PassContext& context) override {
            seen = &context;
            return false;
        }
    } listener{"context", 0};
    assert(Register(listener));
    const PassContext context;
    assert(!BeforeDraw(context));
    assert(listener.seen == &context); // the caller's own, not a copy
    Unregister(listener);
}

/// What is noted when the dispatch is made is there when it is recorded, and lives as long as the dispatch
void Notes() {
    struct : PassListener {
        using PassListener::PassListener;
        int camera{};
        void OnQueueDispatch(u64 cs_hash, DispatchNotes& notes) override {
            if (cs_hash == 5) {
                notes = {.jitter = {0.25f, -0.5f}, .camera_cut = true, .fg_camera = std::make_shared<const int>(42)};
            }
        }
        void OnBeforeDispatch(vk::CommandBuffer, u64 cs_hash, const DispatchNotes& notes) override {
            if (cs_hash == 5) {
                assert(notes.jitter[0] == 0.25f && notes.jitter[1] == -0.5f && notes.camera_cut);
                camera = *static_cast<const int*>(notes.fg_camera.get());
            }
        }
    } listener{"notes", 0};
    assert(Register(listener));
    std::weak_ptr<const void> camera;
    {
        DispatchNotes other, notes;
        QueueDispatch(4, other);
        QueueDispatch(5, notes);
        assert(!other.fg_camera && !other.camera_cut);
        camera = notes.fg_camera;
        BeforeDispatch({}, 4, other);
        assert(listener.camera == 0);
        BeforeDispatch({}, 5, notes);
        assert(listener.camera == 42 && !camera.expired());
    }
    assert(camera.expired());
    Unregister(listener);
}
} // namespace

int main() {
    EmptyList();
    Seen();
    Order();
    NamesAndUnregister();
    LeaveOut();
    DrawContext();
    Notes();
    std::puts("pass-listener-test: ok");
}
