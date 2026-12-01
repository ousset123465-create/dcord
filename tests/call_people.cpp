// SPDX-License-Identifier: AGPL-3.0-or-later
// The call view's participant actions: Up from the controls reaches the faces, Cross opens a
// person's sheet (not ours), and the sheet sends this console's own mute and 0-200 % volume for
// them, and a friend request when they are not a friend yet.
#include "../app/src/screens/voice.cpp"
#include <cassert>
#include <cstdio>

namespace discord
{
const User *find_user(const Snapshot &snapshot, const std::string &id)
{
    if (snapshot.me.id == id)
        return &snapshot.me;
    for (const User &user : snapshot.friends)
        if (user.id == id)
            return &user;
    return nullptr;
}
} // namespace discord

int main()
{
    hui::ui::Fonts fonts;
    hui::app::ArtSet art;
    screens::Ink ink{fonts, art};
    screens::VoiceRoom room(ink);
    hui::ui::Feedback feedback;
    std::vector<discord::Request> requests;

    discord::Snapshot s;
    s.me.id = "1";
    s.me.name = "me";
    discord::User amy;
    amy.id = "3";
    amy.name = "amy";
    amy.is_friend = true;
    s.friends = {amy};
    s.voice.state = discord::VoiceState::connected;
    s.voice.channel_id = "32";
    discord::VoiceSeat me, a, stranger;
    me.user_id = "1";
    a.user_id = "3";
    stranger.user_id = "9"; // not a friend, not known by name
    s.seats["32"] = {me, a, stranger};

    auto nav = [&](hui::Direction d) {
        hui::InputFrame in;
        in.nav = d;
        return room.update(s, in, 0.0f, feedback, requests);
    };
    auto press = [&](hui::Action action) {
        hui::InputFrame in;
        in.pressed = hui::action_bit(action);
        return room.update(s, in, 0.0f, feedback, requests);
    };
    // Applies what the client would (optimistically) to the snapshot.
    auto apply = [&] {
        for (const discord::Request &r : requests)
        {
            if (r.kind == discord::Request::Kind::voice_user)
            {
                const discord::UserAudio audio{r.value, r.mute};
                if (audio == discord::UserAudio{})
                    s.voice.user_audio.erase(r.user_id);
                else
                    s.voice.user_audio[r.user_id] = audio;
            }
            else if (r.kind == discord::Request::Kind::add_friend)
                s.requests_out.insert(r.user_id);
        }
        requests.clear();
    };

    room.open("32");
    assert(nav(hui::Direction::up)); // the faces: me, amy, the stranger (one row)
    assert(press(hui::Action::confirm)); // ourselves: nothing
    assert(requests.empty());
    assert(nav(hui::Direction::right)); // amy
    assert(press(hui::Action::confirm)); // her sheet: Mute for me first
    assert(press(hui::Action::confirm));
    assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::voice_user &&
           requests[0].user_id == "3" && requests[0].mute && requests[0].value == 100);
    apply();
    assert(s.voice.audio_of("3").muted);
    assert(nav(hui::Direction::down)); // Volume: Right adds 10 %, keeps her muted state
    assert(nav(hui::Direction::right));
    assert(requests.size() == 1 && requests[0].value == 110 && requests[0].mute);
    apply();
    for (int i = 0; i < 12; ++i) // up to 200 %, and no further
    {
        nav(hui::Direction::right);
        apply();
    }
    assert(s.voice.audio_of("3").volume == 200);
    assert(requests.empty());
    for (int i = 0; i < 25; ++i) // down to 0, and no further
    {
        nav(hui::Direction::left);
        apply();
    }
    assert(s.voice.audio_of("3").volume == 0);
    assert(press(hui::Action::confirm)); // Cross on the slider: back to 100 %
    assert(requests.size() == 1 && requests[0].value == 100);
    apply();
    assert(nav(hui::Direction::up));
    assert(press(hui::Action::confirm)); // unmute: back at the defaults, nothing kept
    apply();
    assert(s.voice.user_audio.empty());
    // A friend already: Add friend does nothing.
    assert(nav(hui::Direction::down) && nav(hui::Direction::down));
    assert(std::string(screens::person_actions(s, "3").friend_label) == "Friends");
    assert(press(hui::Action::confirm) && requests.empty());
    assert(press(hui::Action::back)); // sheet closed, still on amy
    // The stranger: Add friend sends the request once; then it says so.
    assert(nav(hui::Direction::right));
    assert(press(hui::Action::confirm));
    assert(nav(hui::Direction::down) && nav(hui::Direction::down));
    assert(screens::person_actions(s, "9").can_add_friend);
    assert(press(hui::Action::confirm));
    assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::add_friend && requests[0].user_id == "9");
    apply();
    assert(std::string(screens::person_actions(s, "9").friend_label) == "Request sent");
    assert(press(hui::Action::confirm) && requests.empty());
    // They leave: the sheet closes by itself.
    s.seats["32"] = {me, a};
    assert(nav(hui::Direction::none));
    assert(press(hui::Action::back)); // faces -> controls
    assert(!press(hui::Action::back)); // controls: leaves the screen, the call goes on
    // Mute and Deafen shortcuts still work while a face has the focus.
    room.open("32");
    nav(hui::Direction::up);
    assert(press(hui::Action::west));
    assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::voice_set && requests[0].mute);
    requests.clear();
    assert(nav(hui::Direction::down)); // one row: Down goes back to the controls
    assert(press(hui::Action::confirm)); // Mute control
    assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::voice_set);
    // The profile card: who they are and what they do, and Send message.
    {
        requests.clear();
        discord::Snapshot p = s;
        discord::User &a2 = p.friends[0];
        a2.username = "amy_h";
        a2.presence = discord::Presence::dnd;
        a2.custom_status = "raiding";
        a2.activity_type = 0;
        a2.activity_name = "Chess";
        discord::Guild g;
        g.id = "100";
        g.name = "Alpha";
        discord::Room lounge;
        lounge.id = "32";
        lounge.name = "Lounge";
        g.rooms = {lounge};
        p.guilds = {g};
        const screens::Profile pa = screens::profile_of(p, "3", "32");
        assert(pa.name == "amy" && pa.username == "@amy_h" && pa.status == "Do Not Disturb" &&
               pa.custom_status == "raiding" && pa.activity == "Playing Chess" && pa.place == "In Lounge · Alpha" &&
               !pa.loading);
        // A stranger nobody knows yet: loading, no status made up.
        const screens::Profile ps = screens::profile_of(p, "9", "32");
        assert(ps.loading && ps.name == "Loading…" && ps.status.empty() && ps.username.empty());
        assert(screens::person_actions(p, "3").can_message && !screens::person_actions(p, "1").can_message);
        // Send message: the fourth row; the app opens their DM (take_message), the sheet closes.
        screens::VoiceRoom card(ink);
        card.open("32");
        hui::InputFrame in;
        in.nav = hui::Direction::up;
        card.update(p, in, 0.0f, feedback, requests);
        in.nav = hui::Direction::right;
        card.update(p, in, 0.0f, feedback, requests); // amy
        hui::InputFrame cross;
        cross.pressed = hui::action_bit(hui::Action::confirm);
        card.update(p, cross, 0.0f, feedback, requests); // her card
        in.nav = hui::Direction::down;
        for (int i = 0; i < 5; ++i) // to the last row, and no further
            card.update(p, in, 0.0f, feedback, requests);
        assert(card.take_message().empty());
        card.update(p, cross, 0.0f, feedback, requests);
        assert(requests.empty() && card.take_message() == "3" && card.take_message().empty());
        card.update(p, cross, 0.0f, feedback, requests); // the card is closed: Cross is the face again
        assert(card.take_message().empty());
        puts("Call people: profile card with display name, @username, status + custom status, activity, place; "
             "stranger shows Loading…; Send message opens their DM once passed");
    }
    puts("Call people: faces reachable from controls, own face inert, mute for me, volume 0-200 % in 10 % steps and "
         "reset, defaults dropped, add friend once / Friends / Request sent, sheet closes when they leave, mute/deafen "
         "shortcuts kept passed");
    return 0;
}
