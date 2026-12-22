NFS13Fix - VehicleList Diagnostics v4

Purpose
-------
The v3 output showed that the +0x10 pointer was not sufficient to explain the
lookup result: the game's FindVehicleIndexById returned foundIndex=35 for the
requested ID, but the logged range did not contain that ID and was not sorted.

This diagnostic version logs BOTH pointer fields from the selected descriptor:
  selected + 0x0C
  selected + 0x10

It dumps candidate records at 0x70-byte stride using the associated counts:
  +0x04 count for the +0x0C candidate
  +0x08 count for the +0x10 candidate

It explicitly searches each candidate for requestedId and reports whether its
ordering is ascending. It does NOT modify game memory or change lookup behavior.

Install
-------
Close the game. Extract this ZIP into the local NFS13Fix repository, preserving
paths, and overwrite src/standin.cpp.

Build/deploy from PowerShell:
  .\build.ps1 -Deploy -GameDir "D:\EA\Need for Speed(TM) Most Wanted"

Run the game, enter Free Roam, let the car finish loading, then close the game.
Read the [vehiclelist] lines from NFS13Fix.log.

This patch is diagnostic only. It does not add vehicles or alter VehicleList.
