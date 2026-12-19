defmodule DesktopWebview.BackendTest do
  use ExUnit.Case, async: false

  alias DesktopWebview.{Backend, Codec, Transport}

  setup do
    if pid = Process.whereis(Transport) do
      Process.exit(pid, :kill)
      Process.sleep(20)
    end

    Transport.ensure_started()
    :ok
  end

  defp start_fake_server(handler) do
    parent = self()
    {:ok, listen} = :gen_tcp.listen(0, [:binary, packet: 4, active: false, ip: {127, 0, 0, 1}])
    {:ok, port} = :inet.port(listen)
    on_exit(fn -> :gen_tcp.close(listen) end)

    server =
      spawn(fn ->
        {:ok, sock} = :gen_tcp.accept(listen)
        serve_loop(sock, handler, parent)
      end)

    on_exit(fn -> Process.exit(server, :kill) end)

    {:ok, _} = Transport.connect("127.0.0.1", port)
    :ok
  end

  defp serve_loop(sock, handler, parent) do
    case :gen_tcp.recv(sock, 0, 5_000) do
      {:ok, raw} ->
        req = Jason.decode!(raw)
        method = req["method"]
        params = req["params"]

        result =
          if method == "initialize" do
            %{"protocol_version" => 1}
          else
            send(parent, {:rpc, method, params})
            handler.(method, params)
          end

        :ok = :gen_tcp.send(sock, Jason.encode!(Codec.response(req["id"], result)))
        serve_loop(sock, handler, parent)

      {:error, _} ->
        :ok
    end
  end

  test "open/1 forwards hidden: true and omits hidden when false or unset" do
    start_fake_server(fn
      "window.open", _params -> %{"window_id" => "w1", "webview_id" => "v1"}
      _method, _params -> true
    end)

    assert {:ok, "w1", "v1"} = Backend.open(title: "Hidden", hidden: true)
    assert_receive {:rpc, "window.open", params_hidden}
    assert params_hidden["hidden"] == true

    assert {:ok, "w1", "v1"} = Backend.open(title: "Visible", hidden: false)
    assert_receive {:rpc, "window.open", params_visible}
    refute Map.has_key?(params_visible, "hidden")

    assert {:ok, "w1", "v1"} = Backend.open(title: "Default")
    assert_receive {:rpc, "window.open", params_default}
    refute Map.has_key?(params_default, "hidden")
  end

  test "content_show/4 loads url when only_open is true but webview url is empty" do
    start_fake_server(fn
      "webview.current_url", _params -> ""
      _method, _params -> true
    end)

    assert :ok = Backend.content_show("v1", "w1", "http://127.0.0.1:4000/", true)
    assert_receive {:rpc, "webview.current_url", %{"webview_id" => "v1"}}

    assert_receive {:rpc, "webview.load_url",
                    %{"webview_id" => "v1", "url" => "http://127.0.0.1:4000/"}}

    assert_receive {:rpc, "window.show", %{"window_id" => "w1", "show" => true}}
    assert_receive {:rpc, "window.raise", %{"window_id" => "w1"}}
  end

  test "content_show/4 loads url when only_open is true and webview url is about:blank" do
    start_fake_server(fn
      "webview.current_url", _params -> "about:blank"
      _method, _params -> true
    end)

    assert :ok = Backend.content_show("v1", "w1", "http://127.0.0.1:4000/", true)
    assert_receive {:rpc, "webview.current_url", %{"webview_id" => "v1"}}

    assert_receive {:rpc, "webview.load_url",
                    %{"webview_id" => "v1", "url" => "http://127.0.0.1:4000/"}}
  end

  test "content_show/4 skips load_url when only_open is true and webview already loaded a url" do
    start_fake_server(fn
      "webview.current_url", _params -> "http://127.0.0.1:4000/page"
      _method, _params -> true
    end)

    assert :ok = Backend.content_show("v1", "w1", "http://127.0.0.1:4000/", true)
    assert_receive {:rpc, "webview.current_url", %{"webview_id" => "v1"}}
    refute_receive {:rpc, "webview.load_url", _}, 100
    assert_receive {:rpc, "window.show", %{"window_id" => "w1", "show" => true}}
    assert_receive {:rpc, "window.raise", %{"window_id" => "w1"}}
  end
end
