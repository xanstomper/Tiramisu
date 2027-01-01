// tiramisu/tests/probe_steamworks.cs
// Terraria-style Steamworks init probe. Terraria's managed Steamworks.NET
// layer P/Invokes CSteamworks; this probe mirrors the call order Terraria
// uses (RestartAppIfNecessary(105600), then Init), then checks the bridge's
// client, user and AppID answers. Runs under embedded Mono with
// CSteamworks mapped to the real libcsteamworks-real.so door
// (tests/test_mono_steam.cpp); no Steam client or game files needed.
using System;
using System.Runtime.InteropServices;

class ProbeSteamworks
{
	static int failures = 0;
	static int checks = 0;

	const uint TerrariaAppId = 105600;

	[DllImport("CSteamworks")]
	static extern bool RestartAppIfNecessary(uint appId);

	[DllImport("CSteamworks")]
	static extern bool Init();

	[DllImport("CSteamworks")]
	static extern bool IsSteamRunning();

	[DllImport("CSteamworks")]
	static extern IntPtr SteamClient_();

	[DllImport("CSteamworks")]
	static extern IntPtr ISteamClient_GetISteamUser(
		IntPtr self, int user, int pipe, string version);

	[DllImport("CSteamworks")]
	static extern IntPtr ISteamClient_GetISteamApps(
		IntPtr self, int user, int pipe, string version);

	[DllImport("CSteamworks")]
	static extern IntPtr ISteamClient_GetISteamUtils(
		IntPtr self, int pipe, string version);

	[DllImport("CSteamworks")]
	static extern ulong ISteamUser_GetSteamID();

	[DllImport("CSteamworks")]
	static extern uint ISteamUtils_GetAppID();

	[DllImport("CSteamworks")]
	static extern IntPtr ISteamFriends_GetPersonaName();

	[DllImport("CSteamworks")]
	static extern void Shutdown();

	static void Check(bool cond, string name)
	{
		checks += 1;
		if (cond)
		{
			Console.WriteLine("CHECK-OK " + name);
		}
		else
		{
			failures += 1;
			Console.WriteLine("CHECK-FAIL " + name);
		}
	}

	static int Main()
	{
		Console.WriteLine("PROBE STEAMWORKS start");
		try
		{
			Check(RestartAppIfNecessary(TerrariaAppId) == false,
				"restart-no-relaunch");
			Check(Init(), "init-true");
			Check(IsSteamRunning(), "is-steam-running");

			IntPtr client = SteamClient_();
			Check(client != IntPtr.Zero, "steam-client");

			IntPtr user = ISteamClient_GetISteamUser(
				client, 1, 1, "SteamUser023");
			Check(user != IntPtr.Zero, "steam-user");
			Check(ISteamUser_GetSteamID() == 0x0000000100000001UL,
				"steam-id-local-placeholder");

			IntPtr apps = ISteamClient_GetISteamApps(
				client, 1, 1, "SteamApps008");
			Check(apps != IntPtr.Zero, "steam-apps");

			IntPtr utils = ISteamClient_GetISteamUtils(
				client, 1, "SteamUtils010");
			Check(utils != IntPtr.Zero, "steam-utils");
			Check(ISteamUtils_GetAppID() == TerrariaAppId,
				"app-id-105600");

			IntPtr persona = ISteamFriends_GetPersonaName();
			string name = persona == IntPtr.Zero
				? null
				: Marshal.PtrToStringAnsi(persona);
			Check(name == "TiramisuPlayer", "persona-tiramisuplayer");

			Shutdown();
		}
		catch (Exception e)
		{
			Check(false, "steam-exception " + e.GetType().Name + ": " +
				e.Message);
		}
		Console.WriteLine("PROBE " + (checks - failures) + "/" + checks +
			" checks passed, failures=" + failures);
		if (failures == 0)
		{
			Console.WriteLine("STEAMWORKS-OK");
			return 0;
		}
		Console.WriteLine("STEAMWORKS-FAIL");
		return 1;
	}
}
