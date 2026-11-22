# Round 177: is sunrpc AAC8 good for 3.75 to 3.81 M IOPS?

Mike, 22 November: "make quick work on determining if sunrpc AAC8 with
nfsd FDC9 are good for 3.75-3.81 IOPS and then that calls into question
commit 8f01273f6cefd as regression point".

Round 175's six runs on sunrpc `AAC8…` with nfsd `FDC9…` (`t2-r1382`
to r1387, the boot before this one) read 3.72 to 3.81 M; the three on
`AE79…` (`t2-r1390` to r1392, this boot), which adds `680f709896fa2`
and `8f01273f6cefd`, 3.44 to 3.64.  Round 176 showed the ceiling's
exact sum (`680f709896fa2`) takes no samples, and its one A/B run on
`AAC8…` on this boot, `t2-r1396`, read 3.70.

`iops-aac8.sh`: three more IOPS runs on `AAC8…`, `t2-r1397` to r1399,
on the modules left loaded, no swap.  If they read 3.75 to 3.81, the
boot is not the cause and `8f01273f6cefd` (the high water from the
exact count) is the suspect; next a sunrpc from the tip without it.
