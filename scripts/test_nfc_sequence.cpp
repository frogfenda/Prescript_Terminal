#include "sys/sys_nfc_card.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

using namespace SysNfcCard;

int main()
{
    const char text[] = "enNFC.SEQUENCE\r\n MEDIA.IMAGE:rom/boot\n\n MEDIA.ANIM:rom/boot\n";
    const size_t first = strstr(text, "MEDIA") - text;
    TextSpan payload{}, command{};
    assert(FindPayload(text, strlen(text), first, payload) == Mode::Sequence);
    const uint8_t a[] = {1, 2, 3, 4}, b[] = {5, 6, 7, 8};
    SequenceHistory history;
    size_t next = 99;
    assert(PickCommand(payload, history.Position(a, sizeof(a)), 511, command, next));
    assert(next == 1 && command.length == strlen("MEDIA.IMAGE:rom/boot"));
    assert(!memcmp(command.data, "MEDIA.IMAGE:rom/boot", command.length));
    // Failed enqueue: a retry and a separate card both start at the same first command.
    assert(history.Position(a, sizeof(a)) == 0);
    history.Advance(a, sizeof(a), next);
    assert(history.Position(b, sizeof(b)) == 0);
    history.Advance(b, sizeof(b), 1);
    assert(PickCommand(payload, history.Position(a, sizeof(a)), 511, command, next));
    assert(next == 0 && !memcmp(command.data, "MEDIA.ANIM:rom/boot", command.length));
    history.Advance(a, sizeof(a), next);
    assert(history.Position(a, sizeof(a)) == 0 && history.Position(b, sizeof(b)) == 1);

    const char random[] = "NFC.RANDOM\nMEDIA.STOP\nMEDIA.IMAGE:rom/boot";
    assert(FindPayload(random, strlen(random), 11, payload) == Mode::Random);
    assert(PickCommand(payload, 3, 511, command, next));
    assert(!memcmp(command.data, "MEDIA.IMAGE", 11));
    assert(!PickCommand(payload, 0, 2, command, next));
    const char deck[] = "A.A\nA.B\nA.C\nA.D\nA.E\nA.F\nA.G\nA.H\nA.I\nA.J\nA.K\nA.L";
    RandomHistory randomCards;
    for (unsigned round = 0; round < 4; ++round)
    {
        unsigned seen[2] = {};
        for (unsigned touch = 0; touch < 12; ++touch)
        {
            for (unsigned card = 0; card < 2; ++card)
            {
                const auto uid = card ? b : a;
                const uint32_t entropy = card ? 0 : 8753 + touch * 13;
                size_t retry;
                assert(randomCards.Pick({deck, sizeof(deck)-1}, uid, 4, entropy, 511, command, retry));
                assert(randomCards.Pick({deck, sizeof(deck)-1}, uid, 4, entropy, 511, command, next));
                assert(next == retry && next < 12 && command.data[2] == 'A' + next);
                assert(!(seen[card] & (1u << next)));
                seen[card] |= 1u << next;
                randomCards.Accepted(next);
            }
        }
        assert(seen[0] == 0xfff && seen[1] == 0xfff);
    }
    const char plain[] = "MEDIA.STOP\nPUSH.TEXT:ok";
    assert(FindPayload(plain, strlen(plain), 0, payload) == Mode::All);
    Presence presence;
    assert(presence.ShouldRead(a, sizeof(a)));
    presence.Accepted(a, sizeof(a));
    assert(!presence.ShouldRead(a, sizeof(a)));
    presence.Miss(); presence.Miss();
    assert(!presence.ShouldRead(a, sizeof(a)));
    presence.Miss(); presence.Miss(); presence.Miss();
    assert(presence.ShouldRead(a, sizeof(a)));
}
