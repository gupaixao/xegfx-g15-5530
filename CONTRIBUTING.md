# Contributing

Anyone with an Intel Xe GPU close to this one is welcome to test, open issues and send pull requests.

## Reporting a test

Use the **Test report** issue form, whether it worked or not. A failed boot with a log is as useful as a success.

Remove personal data before posting: serial number, MLB, system UUID, ROM, MAC addresses, user and host names. Never attach your `config.plist` or EFI folder.

Logs worth attaching:

```sh
sysctl -b debug.xegfx_log > xegfx-driver.log
cat /Library/G15Restore/xegfx/resultado/*-ativo/ativo.log > xegfx-boot.log
```

Do not run `spindump` or `stackshot` with this driver loaded: it has panicked the machine.

## Pull requests

| What you are changing | Branch |
|---|---|
| Installer, scripts, documentation | `main` |
| Driver, Metal plugin, framebuffer kexts | [`source`](../../tree/source) (WTLIntelGfx `137618a` plus the changes here) |

One topic per pull request. Say what you tested, on which GPU ID and macOS build, and what you did not test.

Fixes that are not specific to this laptop are better sent to [WTLIntelGfx](https://github.com/watchthelight-labs/WTLIntelGfx), where more machines benefit.

Contributions keep the licence of the folder they touch ([`NOTICE`](NOTICE)).
