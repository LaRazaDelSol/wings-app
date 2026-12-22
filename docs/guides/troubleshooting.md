# Troubleshooting and FAQ

## First, the diagnostics

Open `/data/wings/diagnostics.txt` in Wings' Files tab (or via FTP). It is a plain-text report with no tokens or links, safe to share. The title log `/mnt/sandbox/PPSA99178_000/download0/hui/dev/app.log` has `[WINGS-ART]` lines (covers and popularity) and `[WINGS-FILES]` lines (Files tab); it can contain backend log lines, so read it before posting.

## "Waiting for Wings DL"

Wings DL is not running or not answering on `127.0.0.1:6970`. When Wings starts and nothing answers on that port, it sends the bundled `wings-backend.elf` to the payload loader (`elfldr`) on `127.0.0.1:9021`.

- **Nothing listening on port 9021**: make sure your jailbreak payload loader (`elfldr`) is running, then press **Cross** on **Start the backend**.
- **Stopped after three tries**: Wings stops auto-retrying after three failed attempts in an outage so it does not loop forever. Press **Cross** on **Start the backend** to try again.
- **Another backend is already on port 6970**: Wings never sends its payload while something is already accepting connections on `127.0.0.1:6970`.

## The Wings tile does not appear

Wait ten seconds after copying. Check the file size and SHA-256. Check that kstuff and ShadowMountPlus are loaded. See [Install](../../README.md#install).

## No covers

- Settings, **Wings**, **Download store covers** must be On; **Cover art status** says why not.
- The console clock must be right: HTTPS fails on a wrong date ("certificate expired / not yet valid").
- A network that blocks `1.1.1.1` and `8.8.8.8` on port 443 leaves covers off.
- Roughly one in a few hundred may stay a placeholder (AVIF and animated images are not supported). **Retry failed covers** asks again at once.

## No popularity scores

Popularity needs cover art on. Settings shows the last result, "Last updated" and the number of titles. Titles the index does not know show no score.

## Extraction failed

Common causes to check:

- A wrong or missing **password**: see [Archive passwords](archive-passwords.md).
- An archive with **several packages**: the job waits for your choice ([the waiting-choice dialog](archive-passwords.md#choose-what-to-keep-the-waiting-choice-dialog)). Answer it rather than leaving it.
- An **incomplete multi-part set**: a card warns when numbers are missing. Get the missing parts first.
- A **package for a newer firmware** than your console: check the card's firmware chip and your Link ranking firmware.
- **Not enough free space** on the target drive.

Read the job's message in Downloads and the backend log (Logs tab) for the actual reason.

## The game is not recognised after the download finishes

ShadowMount registers games only when it scans. Wings asks it to scan when a download ends and shows a banner on the Downloads tab. ShadowMountPlus 1.7beta10 and newer scan in the background while Wings is open; older versions wait until Wings closes (the banner's **Close Wings now**). See [After a download: ShadowMount scan](after-install-scan.md).

## A move or copy seems stuck

Files, Options, select the operation, Square cancels it. A large cross-drive move may leave a partial file at the destination.

## Wings looks wrong or crashes

Send `diagnostics.txt` and the `[WINGS-ART]` lines of `app.log` (and `app.prev.log` after a crash).

## FAQ

**Does Wings download games itself?** Yes, through its built-in **Wings DL** backend (`127.0.0.1:6970`).

**Does Wings include game links?** No. Add your own sources in the **Sources** tab.

**Do I still need Pegasus DL?** No. Wings bundles and starts its own backend, Wings DL, which keeps the same local API on `127.0.0.1:6970`. If another compatible backend is already running on that port, Wings leaves it alone.
