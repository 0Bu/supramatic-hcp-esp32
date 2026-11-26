# Matter closure spike

Simulated Closure endpoint for Apple Home UI research. The endpoint reports
test positions and sends no commands to a drive. Product firmware uses the
native HomeKit garage door and Matter OnOff lamp instead.

```sh
spikes/matter-closure/build.sh
```

The build uses the pinned ESP-Matter environment. It has no USB access.
A bench install replaces the flash and requires a verified full backup.
