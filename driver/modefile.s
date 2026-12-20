; DEVS:AudioModes/SBXFI - AHI mode descriptor for sbxfi.audio
; Assemble with: vasmm68k_mot -Fbin -o SBXFI modefile.s
;
; Audio ID $002000xx is provisional (not allocated by the AHI maintainer).

TAG_DONE        equ     0
AHI_TagBase     equ     $80000000
AHI_TagBaseR    equ     $80008000
AHIDB_AudioID   equ     AHI_TagBase+100
AHIDB_Volume    equ     AHI_TagBase+103
AHIDB_Panning   equ     AHI_TagBase+104
AHIDB_Stereo    equ     AHI_TagBase+105
AHIDB_HiFi      equ     AHI_TagBase+106
AHIDB_MultTable equ     AHI_TagBase+108
AHIDB_Name      equ     AHI_TagBaseR+109

TRUE            equ     1
FALSE           equ     0

mode    macro   ; id, panning, hifi, name
        dc.b    "AUDM"
        dc.l    .e\@-.s\@
.s\@:
        dc.l    AHIDB_AudioID,\1
        dc.l    AHIDB_Volume,TRUE
        dc.l    AHIDB_Panning,\2
        dc.l    AHIDB_Stereo,TRUE
        dc.l    AHIDB_HiFi,\3
        dc.l    AHIDB_MultTable,FALSE
        dc.l    AHIDB_Name,.n\@-.s\@
        dc.l    TAG_DONE
.n\@:   dc.b    \4,0
        even
.e\@:
        endm

        dc.b    "FORM"
        dc.l    formend-start
start:
        dc.b    "AHIM"

        dc.b    "AUDN"
        dc.l    .e-.s
.s:     dc.b    "sbxfi",0
        even
.e:

        mode    $00200001,TRUE,FALSE,"SBXFI: 16 bit stereo++"
        mode    $00200002,FALSE,FALSE,"SBXFI: 16 bit stereo"
        mode    $00200003,TRUE,TRUE,"SBXFI: HiFi 24 bit stereo++"
        mode    $00200004,FALSE,TRUE,"SBXFI: HiFi 24 bit stereo"
formend:
