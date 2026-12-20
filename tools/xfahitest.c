/*
 * xfahitest - play a sine through sbxfi.audio with the AHI low-level API.
 *
 * xfahitest [MODE=$00200001] [FREQ=1000] [SECS=3] [VOL=30] [MIXFREQ=48000]
 *           [PAN=L|C|R]
 *
 * Reports how often the AHI player hook ran (it is called from the
 * driver's refill interrupt, so ~PlayerFreq calls per second mean the
 * card is consuming the buffer at the right speed).
 *
 * Adapted from ca0106-ahi tools/ahitest.c.  GPL-2.0-or-later.
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <devices/ahi.h>
#include <utility/hooks.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/ahi.h>
#include <stdlib.h>
#include <math.h>

struct Library *AHIBase;

static volatile ULONG play_calls;

static ULONG player_hook(struct Hook *h __asm("a0"), struct AHIAudioCtrl *ac __asm("a2"),
                         APTR msg __asm("a1"))
{
    (void)h; (void)ac; (void)msg;
    play_calls++;
    return 0;
}

static struct Hook PlayHook = { { 0 }, (ULONG (*)())player_hook, 0, 0 };

int main(void)
{
    LONG *args[6] = { 0 };
    struct RDArgs *rda;
    struct MsgPort *port = NULL;
    struct AHIRequest *req = NULL;
    struct AHIAudioCtrl *ac = NULL;
    struct AHISampleInfo si;
    WORD *sample = NULL;
    ULONG mode = 0x00200001, freq = 1000, secs = 3, vol = 30, mixfreq = 48000;
    ULONG len, i, got_mix = 0, playerfreq = 50, panning = TRUE, pan = 0x8000;
    char name[64];
    int rc = RETURN_FAIL;

    rda = ReadArgs("MODE/K,FREQ/N,SECS/N,VOL/N,MIXFREQ/N,PAN/K", (LONG *)args, NULL);
    if (!rda)
    {
        PrintFault(IoErr(), "xfahitest");
        return RETURN_FAIL;
    }
    if (args[0])
    {
        char *s = (char *)args[0];
        if (*s == '$') s++;
        else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
        mode = strtoul(s, NULL, 16);
    }
    if (args[1]) freq = *args[1];
    if (args[2]) secs = *args[2];
    if (args[3]) vol = *args[3];
    if (args[4]) mixfreq = *args[4];
    if (args[5])
    {
        char c = *(char *)args[5];
        pan = (c == 'L' || c == 'l') ? 0 : (c == 'R' || c == 'r') ? 0x10000 : 0x8000;
    }
    if (vol > 100)
        vol = 100;

    port = CreateMsgPort();
    if (port)
        req = (struct AHIRequest *)CreateIORequest(port, sizeof(*req));
    if (!req)
        goto out;
    req->ahir_Version = 4;
    if (OpenDevice(AHINAME, AHI_NO_UNIT, (struct IORequest *)req, 0))
    {
        Printf("xfahitest: cannot open ahi.device v4\n");
        req->ahir_Std.io_Device = NULL;
        goto out;
    }
    AHIBase = (struct Library *)req->ahir_Std.io_Device;

    name[0] = 0;
    AHI_GetAudioAttrs(mode, NULL, AHIDB_BufferLen, sizeof(name), AHIDB_Name, (ULONG)name,
                      AHIDB_Panning, (ULONG)&panning, TAG_DONE);
    Printf("mode $%08lx \"%s\"%s\n", mode, (LONG)name,
           (LONG)(panning ? "" : " (no panning: channel 0 = left)"));

    ac = AHI_AllocAudio(AHIA_AudioID, mode,
                        AHIA_MixFreq, mixfreq,
                        AHIA_Channels, 1,
                        AHIA_Sounds, 1,
                        AHIA_PlayerFunc, (ULONG)&PlayHook,
                        AHIA_PlayerFreq, playerfreq << 16,
                        AHIA_MinPlayerFreq, playerfreq << 16,
                        AHIA_MaxPlayerFreq, playerfreq << 16,
                        TAG_DONE);
    if (!ac)
    {
        Printf("xfahitest: AHI_AllocAudio failed (card not found or init failed)\n");
        goto out;
    }
    AHI_ControlAudio(ac, AHIC_MixFreq_Query, (ULONG)&got_mix, TAG_DONE);
    Printf("allocated, mixing at %lu Hz\n", got_mix);

    /* one second of a sine at the mixing rate, looped */
    len = got_mix;
    sample = AllocVec(len * 2, MEMF_PUBLIC);
    if (!sample)
        goto out;
    for (i = 0; i < len; i++)
        sample[i] = (WORD)(sin(2.0 * 3.14159265358979 * freq * i / len) * 32767.0);
    si.ahisi_Type = AHIST_M16S;
    si.ahisi_Address = sample;
    si.ahisi_Length = len;
    if (AHI_LoadSound(0, AHIST_SAMPLE, &si, ac) != AHIE_OK)
    {
        Printf("xfahitest: AHI_LoadSound failed\n");
        goto out;
    }

    if (AHI_ControlAudio(ac, AHIC_Play, TRUE, TAG_DONE) != AHIE_OK)
    {
        Printf("xfahitest: AHIC_Play failed\n");
        goto out;
    }
    AHI_Play(ac, AHIP_BeginChannel, 0,
             AHIP_Freq, got_mix,
             AHIP_Vol, (vol * 0x10000) / 100,
             AHIP_Pan, pan,
             AHIP_Sound, 0,
             AHIP_EndChannel, 0,
             TAG_DONE);
    Printf("playing %lu Hz for %lu s (Ctrl-C stops)\n", freq, secs);

    for (i = 0; i < secs * 10; i++)
    {
        if (SetSignal(0, 0) & SIGBREAKF_CTRL_C)
            break;
        Delay(5);
    }
    AHI_ControlAudio(ac, AHIC_Play, FALSE, TAG_DONE);

    Printf("player hook: %lu calls in %lu s (expect ~%lu)\n", play_calls,
           i / 10, (i / 10) * playerfreq);
    rc = (i >= 10 && play_calls * 10 < (i / 10) * playerfreq * 8) ? RETURN_WARN : RETURN_OK;
    if (rc == RETURN_WARN)
        Printf("WARNING: the player hook ran too rarely - the card is not "
               "consuming the buffer at the expected speed\n");

out:
    if (ac)
        AHI_FreeAudio(ac);
    if (sample)
        FreeVec(sample);
    if (req && req->ahir_Std.io_Device)
        CloseDevice((struct IORequest *)req);
    if (req)
        DeleteIORequest((struct IORequest *)req);
    if (port)
        DeleteMsgPort(port);
    FreeArgs(rda);
    return rc;
}
