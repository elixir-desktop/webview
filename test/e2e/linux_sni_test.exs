defmodule DesktopWebview.E2E.LinuxSniTest do
  use ExUnit.Case, async: false

  @moduletag :e2e

  if match?({:unix, :linux}, :os.type()) do
    alias DesktopWebview.{BeamFixture, Binary, Launcher, Transport}

    # Minimal valid 1x1 RGBA PNG.
    @png_1x1 Base.decode64!(
               "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg=="
             )

    setup do
      unless Binary.available?() do
        flunk("DesktopWebView binary missing at #{Binary.path()}")
      end

      :ok
    end

    test "exposes StatusNotifierItem and DBusMenu on session bus and refreshes on menu.update" do
      unless System.get_env("DBUS_SESSION_BUS_ADDRESS") && System.find_executable("gdbus") do
        IO.puts("Skipping D-Bus SNI inspection: DBUS_SESSION_BUS_ADDRESS or gdbus missing")
      else
        {:ok, launcher} = Launcher.start(test_rpc: true, lifetime: :reconnect)

        on_exit(fn -> BeamFixture.stop_host(launcher) end)

        BeamFixture.attach_transport!(launcher.listen_port)
        Transport.subscribe(self())

        assert {:ok, %{"icon_id" => iid}} =
                 Transport.call("icon.create", %{
                   "png_base64" => Base.encode64(@png_1x1)
                 })

        dom1 = %{
          "tag" => "menu",
          "attrs" => %{},
          "children" => [
            %{"tag" => "item", "attrs" => %{"onclick" => "open"}, "children" => ["Open"]}
          ]
        }

        assert {:ok, %{"menu_id" => mid}} =
                 Transport.call("menu.create", %{"kind" => "popup", "dom" => dom1})

        assert {:ok, %{"tray_id" => tid}} =
                 Transport.call("tray.create", %{"icon_id" => iid, "menu_id" => mid})

        bus_name = wait_for_sni_bus_name!(launcher.os_pid)

        {props_out, 0} =
          System.cmd("gdbus", [
            "call",
            "--session",
            "--dest",
            bus_name,
            "--object-path",
            "/StatusNotifierItem",
            "--method",
            "org.freedesktop.DBus.Properties.GetAll",
            "org.kde.StatusNotifierItem"
          ])

        assert props_out =~ "'Menu': <objectpath '/MenuBar'>"
        assert props_out =~ "'ItemIsMenu': <true>"
        assert props_out =~ "'IconPixmap': <[(1, 1,"

        dom2 = %{
          "tag" => "menu",
          "attrs" => %{},
          "children" => [
            %{
              "tag" => "item",
              "attrs" => %{"onclick" => "refresh_hit"},
              "children" => ["Refresh"]
            }
          ]
        }

        assert {:ok, true} =
                 Transport.call("menu.update", %{"menu_id" => mid, "dom" => dom2})

        {layout_out, 0} =
          System.cmd("gdbus", [
            "call",
            "--session",
            "--dest",
            bus_name,
            "--object-path",
            "/MenuBar",
            "--method",
            "com.canonical.dbusmenu.GetLayout",
            "--",
            "0",
            "-1",
            "[]"
          ])

        assert layout_out =~ "Refresh"

        {_, 0} =
          System.cmd("gdbus", [
            "call",
            "--session",
            "--dest",
            bus_name,
            "--object-path",
            "/MenuBar",
            "--method",
            "com.canonical.dbusmenu.Event",
            "1",
            "clicked",
            "<''>",
            "0"
          ])

        assert_receive {:edw_event, "event.menu.click",
                        %{"menu_id" => ^mid, "onclick" => "refresh_hit"}},
                       3_000

        {_, 0} =
          System.cmd("gdbus", [
            "call",
            "--session",
            "--dest",
            bus_name,
            "--object-path",
            "/StatusNotifierItem",
            "--method",
            "org.kde.StatusNotifierItem.Activate",
            "0",
            "0"
          ])

        assert_receive {:edw_event, "event.tray.click", %{"tray_id" => ^tid}}, 3_000

        assert {:ok, true} = Transport.call("tray.destroy", %{"tray_id" => tid})
      end
    end

    test "menu-less tray reports ItemIsMenu=false and updates when tray.set_menu attaches a menu" do
      unless System.get_env("DBUS_SESSION_BUS_ADDRESS") && System.find_executable("gdbus") do
        IO.puts("Skipping D-Bus SNI inspection: DBUS_SESSION_BUS_ADDRESS or gdbus missing")
      else
        {:ok, launcher} = Launcher.start(test_rpc: true, lifetime: :reconnect)
        on_exit(fn -> BeamFixture.stop_host(launcher) end)

        BeamFixture.attach_transport!(launcher.listen_port)
        Transport.subscribe(self())

        assert {:ok, %{"icon_id" => iid}} =
                 Transport.call("icon.create", %{
                   "png_base64" => Base.encode64(@png_1x1)
                 })

        assert {:ok, %{"tray_id" => tid}} = Transport.call("tray.create", %{"icon_id" => iid})

        bus_name = wait_for_sni_bus_name!(launcher.os_pid)

        {props_before, 0} =
          System.cmd("gdbus", [
            "call",
            "--session",
            "--dest",
            bus_name,
            "--object-path",
            "/StatusNotifierItem",
            "--method",
            "org.freedesktop.DBus.Properties.GetAll",
            "org.kde.StatusNotifierItem"
          ])

        assert props_before =~ "'ItemIsMenu': <false>"
        assert props_before =~ "'Menu': <objectpath '/NO_DBUSMENU'>"

        {_, 0} =
          System.cmd("gdbus", [
            "call",
            "--session",
            "--dest",
            bus_name,
            "--object-path",
            "/StatusNotifierItem",
            "--method",
            "org.kde.StatusNotifierItem.Activate",
            "0",
            "0"
          ])

        assert_receive {:edw_event, "event.tray.click", %{"tray_id" => ^tid}}, 3_000

        dom = %{
          "tag" => "menu",
          "attrs" => %{},
          "children" => [
            %{"tag" => "item", "attrs" => %{"onclick" => "open"}, "children" => ["Open"]}
          ]
        }

        assert {:ok, %{"menu_id" => mid}} =
                 Transport.call("menu.create", %{"kind" => "popup", "dom" => dom})

        assert {:ok, true} =
                 Transport.call("tray.set_menu", %{"tray_id" => tid, "menu_id" => mid})

        {props_after, 0} =
          System.cmd("gdbus", [
            "call",
            "--session",
            "--dest",
            bus_name,
            "--object-path",
            "/StatusNotifierItem",
            "--method",
            "org.freedesktop.DBus.Properties.GetAll",
            "org.kde.StatusNotifierItem"
          ])

        assert props_after =~ "'ItemIsMenu': <true>"
        assert props_after =~ "'Menu': <objectpath '/MenuBar'>"

        assert {:ok, true} = Transport.call("tray.destroy", %{"tray_id" => tid})
      end
    end

    test "resolves <exe_basename>.ini beside executable without --edw-config" do
      dir = BeamFixture.tmp_dir("edw-exe-ini")
      on_exit(fn -> File.rm_rf(dir) end)

      custom_bin = Path.join(dir, "CustomLinuxHost")
      File.cp!(Binary.path(), custom_bin)
      File.chmod!(custom_bin, 0o755)

      instance_id = BeamFixture.unique_id("exe-ini")

      File.write!(Path.join(dir, "CustomLinuxHost.ini"), """
      [lifetime]
      instances = single
      instance_id = #{instance_id}
      """)

      {:ok, launcher} = Launcher.start(binary: custom_bin, test_rpc: false, lifetime: :reconnect)
      on_exit(fn -> BeamFixture.stop_host(launcher) end)

      BeamFixture.attach_transport!(launcher.listen_port)
      Transport.subscribe(self())

      {out, status} =
        Launcher.oneshot(["--edw-no-beam", "ddrive://via-exe-ini"], binary: custom_bin)

      assert status == 0, out
      refute out =~ "listening "

      assert_receive {:edw_event, "event.system.open_url", %{"url" => "ddrive://via-exe-ini"}},
                     5_000
    end

    defp wait_for_sni_bus_name!(os_pid, seen \\ MapSet.new(), attempts \\ 30)

    defp wait_for_sni_bus_name!(_os_pid, _seen, 0),
      do: flunk("StatusNotifierItem bus name did not appear")

    defp wait_for_sni_bus_name!(os_pid, seen, attempts) do
      {out, 0} =
        System.cmd("gdbus", [
          "call",
          "--session",
          "--dest",
          "org.freedesktop.DBus",
          "--object-path",
          "/org/freedesktop/DBus",
          "--method",
          "org.freedesktop.DBus.ListNames"
        ])

      regex = ~r/org\.kde\.StatusNotifierItem-#{os_pid}-\d+/

      match =
        Regex.scan(regex, out)
        |> List.flatten()
        |> Enum.find(fn name -> not MapSet.member?(seen, name) end)

      case match do
        name when is_binary(name) ->
          name

        nil ->
          Process.sleep(100)
          wait_for_sni_bus_name!(os_pid, seen, attempts - 1)
      end
    end
  end
end
