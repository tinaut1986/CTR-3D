# Multiplayer between consoles

One player per console, 2 to 4 consoles on the same Wi-Fi. Every console runs the
whole game for every player from the same pads (lockstep) and draws only its own
player's view.

| Part | Where |
|---|---|
| Own view instead of the split screen | `include/ctr_own_view.h`, `game/OwnView.c` |
| Same race from the same pads (seed, clocks, state sum) | `game/MAIN/MainLockstep.c` |
| Room, rounds, pad exchange | `platform/native_netplay.c` |
| UDP socket (own translation unit) | `platform/native_netsock.c` |
| Room screen (MULTIPLAYER tab) | `platform/n3ds/n3ds_bottomui.c` |
| Scripted tests on the PC | `platform/native_mp_test.c` |

## How a round goes

1. One console creates a room (UDP port 17427); the others find it by broadcast
   and join. Both need the same build (version and commit).
2. START sends the host's settings (unlocks, cheats, battle rules, characters) and
   a seed. Every console loads the main menu again with them; its own settings come
   back when the round ends.
3. From that menu on, each console is one pad of the original game: modes,
   characters and tracks are chosen in the game's own menus.
4. Frames that run game logic are numbered. The pad read in frame `f` is used in
   frame `f + delay` (2, more with a slow network), and a frame waits until every
   player's pad for it is there. Loading frames are not numbered.
5. Every 32 frames the consoles compare a sum of the state. If they differ, the host
   starts a new round (back to the menu, still connected), twice at most.
6. A console that says nothing for 12 s, or leaves, ends the round for all.

## Pace

Races run their logic at 60 Hz on every console, menus at 30. A console that has no time
to draw 60 pictures a second skips some (`n3ds_framepace.c`), and the race keeps its speed
on all of them. The pace is not each console's own: the host's pad says it for every
numbered frame, so all of them change in the same one. When a console says in its pad that
it does not even keep up by skipping (`NetPlay_NoteWork`, the average work of 64 frames, twice in a row),
the host takes the round to 30, and tries 60 again after 10 s, then 20, up to 80. With
30 fps chosen on the host the whole round is at 30.

## Tests on the PC

Internal build, one process per player:

```sh
./ctr_native --mp-test "net=1,frames=1500,shot=300,out=a" --net-host 2
./ctr_native --mp-test "net=1,frames=1500,shot=300,out=b" --net-join 127.0.0.1
```

`a.txt` and `b.txt` must be the same. `--net-sim 30,20,10` adds 30 ms, up to 20 ms
more at random, and loses 10 % of the packets. The other keys (`row=`, `dirty=`,
`break=`, `finish=`, `slow=`...) are in the header of `native_mp_test.c`.
