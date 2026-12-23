#include "ReceiveCommands.hh"

#include <inttypes.h>
#include <string.h>

#include <bit>
#include <memory>
#include <phosg/Filesystem.hh>
#include <phosg/Hash.hh>
#include <phosg/Network.hh>
#include <phosg/Random.hh>
#include <phosg/Strings.hh>
#include <phosg/Time.hh>

#include "ChatCommands.hh"
#include "Compression.hh"
#include "Episode3/Tournament.hh"
#include "ExpressionEnvironment.hh"
#include "GameServer.hh"
#include "HTTPServer.hh"
#include "IPStackSimulator.hh"
#include "ItemCreator.hh"
#include "Loggers.hh"
#include "PSOProtocol.hh"
#include "ProxyCommands.hh"
#include "ReceiveSubcommands.hh"
#include "SendCommands.hh"
#include "StaticGameData.hh"
#include "Text.hh"

const char* BATTLE_TABLE_DISCONNECT_HOOK_NAME = "battle_table_state";
const char* QUEST_BARRIER_DISCONNECT_HOOK_NAME = "quest_barrier";
const char* ADD_NEXT_CLIENT_DISCONNECT_HOOK_NAME = "add_next_game_client";

asio::awaitable<void> on_connect(std::shared_ptr<Client> c) {
  if (c->s->data->default_switch_assist_enabled) {
    c->set_flag(Client::Flag::SWITCH_ASSIST_ENABLED);
  }

  switch (c->server_behavior) {
    case ServerBehavior::PC_CONSOLE_DETECT: {
      uint16_t pc_port = c->s->data->name_to_port_config.at("pc").port;
      uint16_t console_port = c->s->data->name_to_port_config.at("gc-us3").port;
      send_pc_console_split_reconnect(c, c->s->data->connect_address_for_client(c), pc_port, console_port);
      // TODO: There appears to be a bug that occurs rarely when a client connects to this port; sometimes it
      // disconnects before receiving the data it needs. My hypothesis is that there's either a bug in Channel where
      // the data isn't being sent before the RST, or there's a bug in AVE-TCP where it doesn't forward the last data
      // to the app if the RST is received on the same frame as the last PSH. In either case, waiting a short amount of
      // time here should mitigate it.
      co_await async_sleep(std::chrono::seconds(2));
      c->channel->disconnect();
      break;
    }
    case ServerBehavior::GAME_SERVER:
      send_server_init(c, SendServerInitFlag::IS_INITIAL_CONNECTION);
      break;
    case ServerBehavior::PATCH_SERVER_PC:
      c->channel->version = Version::PC_PATCH;
      send_server_init(c, 0);
      break;
    case ServerBehavior::PATCH_SERVER_BB:
      c->channel->version = Version::BB_PATCH;
      send_server_init(c, 0);
      break;
    default:
      c->log.error_f("Unimplemented behavior: {}", static_cast<int64_t>(c->server_behavior));
  }
}

void on_disconnect(std::shared_ptr<Client> c) {
  // If the client was in a lobby, remove them and notify the other clients
  auto l = c->lobby.lock();
  auto server = c->server.lock();
  if (server) {
    auto s = server->get_state();
    if (l) {
      s->remove_client_from_lobby(c);
    }
    s->events.on_client_disconnect(c->ev_source());
  }
  // Note: The client's GameData destructor should save their player data shortly after this point
}

static void send_main_menu(std::shared_ptr<Client> c) {
  auto main_menu = std::make_shared<Menu>(MenuID::MAIN, c->s->data->name);
  main_menu->items.emplace_back(
      MainMenuItemID::GO_TO_LOBBY, "Go to lobby",
      [wc = std::weak_ptr<Client>(c)]() -> std::string {
        auto c = wc.lock();
        if (!c) {
          return "";
        }

        size_t num_players = 0;
        size_t num_games = 0;
        size_t num_compatible_games = 0;
        for (const auto& it : c->s->id_to_lobby) {
          const auto& l = it.second;
          if (l->is_game()) {
            num_games++;
            if (l->version_is_allowed(c->version()) && (l->is_ep3() == is_ep3(c->version()))) {
              num_compatible_games++;
            }
          }
          num_players += l->count_clients();
        }
        return std::format(
            "$C6{}$C7 players online\n$C6{}$C7 games\n$C6{}$C7 compatible games",
            num_players, num_games, num_compatible_games);
      },
      0);
  main_menu->items.emplace_back(MainMenuItemID::INFORMATION, "Information",
      "View server\ninformation", MenuItem::Flag::INVISIBLE_ON_DC_PROTOS | MenuItem::Flag::REQUIRES_MESSAGE_BOXES);

  uint32_t proxy_destinations_menu_item_flags =
      (c->s->data->proxy_destinations_dc.empty() ? MenuItem::Flag::INVISIBLE_ON_DC : 0) |
      (c->s->data->proxy_destinations_pc.empty() ? MenuItem::Flag::INVISIBLE_ON_PC : 0) |
      (c->s->data->proxy_destinations_gc.empty() ? MenuItem::Flag::INVISIBLE_ON_GC : 0) |
      (c->s->data->proxy_destinations_xb.empty() ? MenuItem::Flag::INVISIBLE_ON_XB : 0) |
      MenuItem::Flag::INVISIBLE_ON_BB;
  main_menu->items.emplace_back(MainMenuItemID::PROXY_DESTINATIONS, "Proxy server",
      "Connect to another\nserver through the\nproxy", proxy_destinations_menu_item_flags);

  main_menu->items.emplace_back(MainMenuItemID::DOWNLOAD_QUESTS, "Download quests",
      "Download quests", MenuItem::Flag::INVISIBLE_ON_DC_PROTOS | MenuItem::Flag::INVISIBLE_ON_PC_NTE | MenuItem::Flag::INVISIBLE_ON_BB);
  if (!c->s->data->client_functions->patch_menu_empty(c->specific_version)) {
    main_menu->items.emplace_back(MainMenuItemID::PATCH_SWITCHES, "Patches",
        "Change game\nbehaviors", MenuItem::Flag::REQUIRES_SEND_FUNCTION_CALL_RUNS_CODE);
  }
  if (!c->s->data->dol_file_index->empty()) {
    main_menu->items.emplace_back(MainMenuItemID::PROGRAMS, "Programs",
        "Run GameCube\nprograms", MenuItem::Flag::GC_ONLY | MenuItem::Flag::REQUIRES_SEND_FUNCTION_CALL_RUNS_CODE | MenuItem::Flag::REQUIRES_SAVE_DISABLED);
  }
  main_menu->items.emplace_back(MainMenuItemID::DISCONNECT, "Disconnect", "Disconnect", 0);
  main_menu->items.emplace_back(MainMenuItemID::CLEAR_LICENSE, "Clear license",
      "Disconnect with an\ninvalid license error\nso you can enter a\ndifferent serial\nnumber, access key,\nor password",
      MenuItem::Flag::INVISIBLE_ON_DC_PROTOS | MenuItem::Flag::INVISIBLE_ON_PC_NTE | MenuItem::Flag::INVISIBLE_ON_XB | MenuItem::Flag::INVISIBLE_ON_BB);

  send_menu(c, main_menu);
}

static void send_proxy_destinations_menu(std::shared_ptr<Client> c) {
  send_menu(c, c->s->data->proxy_destinations_menu(c->version()));
}

static std::shared_ptr<const Menu> proxy_options_menu_for_client(std::shared_ptr<const Client> c) {
  if (!c->login) {
    throw std::logic_error("client is not logged in");
  }

  auto ret = std::make_shared<Menu>(MenuID::PROXY_OPTIONS, "Proxy options");
  ret->items.emplace_back(ProxyOptionsMenuItemID::GO_BACK, "Go back", "Return to the\nProxy Server menu", 0);

  auto add_bool_option = [&](uint32_t item_id, bool is_enabled, const char* text, const char* description) -> void {
    std::string option = is_enabled ? "* " : "- ";
    option += text;
    ret->items.emplace_back(item_id, option, description, 0);
  };
  auto add_flag_option = [&](uint32_t item_id, Client::Flag flag, const char* text, const char* description) -> void {
    add_bool_option(item_id, c->check_flag(flag), text, description);
  };

  if (c->can_use_chat_commands()) {
    add_flag_option(ProxyOptionsMenuItemID::CHAT_COMMANDS, Client::Flag::PROXY_CHAT_COMMANDS_ENABLED,
        "Chat commands", "Enable chat\ncommands");
  }
  add_flag_option(ProxyOptionsMenuItemID::PLAYER_NOTIFICATIONS, Client::Flag::PROXY_PLAYER_NOTIFICATIONS_ENABLED,
      "Player notifs", "Show a message\nwhen other players\njoin or leave");
  static const char* item_drop_notifs_description = "Enable item drop\nnotifications:\n- No: no notifs\n- Rare: rares only\n- Item: all items\nbut not Meseta\n- Every: everything";
  if (!is_ep3(c->version())) {
    switch (c->get_drop_notification_mode()) {
      case Client::ItemDropNotificationMode::NOTHING:
        ret->items.emplace_back(ProxyOptionsMenuItemID::DROP_NOTIFICATIONS, "No drop notifs", item_drop_notifs_description, 0);
        break;
      case Client::ItemDropNotificationMode::RARES_ONLY:
        ret->items.emplace_back(ProxyOptionsMenuItemID::DROP_NOTIFICATIONS, "Rare drop notifs", item_drop_notifs_description, 0);
        break;
      case Client::ItemDropNotificationMode::ALL_ITEMS:
        ret->items.emplace_back(ProxyOptionsMenuItemID::DROP_NOTIFICATIONS, "Item drop notifs", item_drop_notifs_description, 0);
        break;
      case Client::ItemDropNotificationMode::ALL_ITEMS_INCLUDING_MESETA:
        ret->items.emplace_back(ProxyOptionsMenuItemID::DROP_NOTIFICATIONS, "Every drop notif", item_drop_notifs_description, 0);
        break;
    }
  }
  add_bool_option(ProxyOptionsMenuItemID::BLOCK_EVENTS, (c->override_lobby_event != 0xFF),
      "Block events", "Disable seasonal\nevents in the lobby\nand in games");
  add_flag_option(ProxyOptionsMenuItemID::BLOCK_PATCHES, Client::Flag::PROXY_BLOCK_FUNCTION_CALLS,
      "Block patches", "Disable patches sent\nby the remote server");
  if (!is_ep3(c->version())) {
    add_flag_option(ProxyOptionsMenuItemID::SWITCH_ASSIST, Client::Flag::SWITCH_ASSIST_ENABLED,
        "Switch assist", "Automatically unlock\nmulti-player doors\nwhen you step on\nany of the door\'s\nswitches");
  }
  if ((c->s->data->cheat_mode_behavior != DataIndex::BehaviorSwitch::OFF) ||
      c->login->account->check_flag(Account::Flag::CHEAT_ANYWHERE)) {
    if (!is_ep3(c->version())) {
      add_flag_option(ProxyOptionsMenuItemID::INFINITE_HP, Client::Flag::INFINITE_HP_ENABLED,
          "Infinite HP", "Enable automatic HP\nrestoration when\nyou are hit by an\nenemy or trap\n\nCannot revive you\nfrom one-hit kills");
      add_flag_option(ProxyOptionsMenuItemID::INFINITE_TP, Client::Flag::INFINITE_TP_ENABLED,
          "Infinite TP", "Enable automatic TP\nrestoration when\nyou cast any\ntechnique");
      add_flag_option(ProxyOptionsMenuItemID::FAST_KILLS, Client::Flag::FAST_KILLS_ENABLED,
          "Fast kills", "Enable one-hit kills\nfor all enemies\nexcept bosses");
    } else {
      add_flag_option(ProxyOptionsMenuItemID::EP3_INFINITE_MESETA, Client::Flag::PROXY_EP3_INFINITE_MESETA_ENABLED,
          "Inf Meseta", "Fix Meseta value\nat 1,000,000");
      add_flag_option(ProxyOptionsMenuItemID::EP3_INFINITE_TIME, Client::Flag::PROXY_EP3_INFINITE_TIME_ENABLED,
          "Infinite time", "Disable overall and\nper-phase time limits\nin battle");
      add_flag_option(ProxyOptionsMenuItemID::EP3_UNMASK_WHISPERS, Client::Flag::PROXY_EP3_UNMASK_WHISPERS,
          "Show whispers", "Show contents of\nwhisper messages\neven if they are not\nfor you");
    }
  }
  if (c->s->data->proxy_allow_save_files) {
    add_flag_option(ProxyOptionsMenuItemID::SAVE_FILES, Client::Flag::PROXY_SAVE_FILES,
        "Save files", "Save local copies of\nfiles from the\nremote server\n(quests, etc.)");
  }
  return ret;
}

static asio::awaitable<void> send_auto_patches_if_needed(std::shared_ptr<Client> c) {
  if (c->login->account->auto_patches_enabled.empty() &&
      ((c->version() != Version::BB_V4) || c->s->data->bb_required_patches.empty()) &&
      c->s->data->auto_patches.empty()) {
    c->set_flag(Client::Flag::HAS_AUTO_PATCHES);
  }

  if (!c->check_flag(Client::Flag::HAS_AUTO_PATCHES) && c->check_flag(Client::Flag::HAS_SEND_FUNCTION_CALL)) {
    c->set_flag(Client::Flag::HAS_AUTO_PATCHES);
    co_await prepare_client_for_patches(c);

    std::unordered_set<std::shared_ptr<const ClientFunctionIndex::Function>> functions_to_send;
    if (c->version() == Version::BB_V4) {
      for (const auto& patch_name : c->s->data->bb_required_patches) {
        try {
          functions_to_send.emplace(c->s->data->client_functions->get(patch_name, c->specific_version));
        } catch (const std::out_of_range&) {
          std::string message = std::format(
              "Your client is not compatible with a\nrequired patch on this server.\n\nClient version: {}\nPatch name: {}", str_for_specific_version(c->specific_version), patch_name);
          send_message_box(c, message);
          c->channel->disconnect();
          co_return;
        }
      }
    }
    for (const auto& patch_name : c->s->data->auto_patches) {
      try {
        functions_to_send.emplace(c->s->data->client_functions->get(patch_name, c->specific_version));
      } catch (const std::out_of_range&) {
        c->log.warning_f("Server has auto patch {} enabled, but it is not available for specific_version {}",
            patch_name, str_for_specific_version(c->specific_version));
      }
    }
    for (const auto& patch_name : c->login->account->auto_patches_enabled) {
      try {
        functions_to_send.emplace(c->s->data->client_functions->get(patch_name, c->specific_version));
      } catch (const std::out_of_range&) {
        c->log.warning_f("Client has auto patch {} enabled, but it is not available for specific_version {}",
            patch_name, str_for_specific_version(c->specific_version));
      }
    }

    co_await send_function_call_multi(c, functions_to_send);
  }
}

asio::awaitable<void> start_login_server_procedure(std::shared_ptr<Client> c) {
  if (c->lobby.lock()) {
    send_self_leave_notification(c);
    c->s->remove_client_from_lobby(c);
  }

  if (c->s->data->pre_lobby_event && (!is_ep3(c->version()) || (c->s->data->ep3_menu_song < 0))) {
    send_change_event(c, c->s->data->pre_lobby_event);
  }

  send_server_time(c);

  if (c->version() == Version::BB_V4) {
    // This implicitly loads the client's account and player data from disk
    send_save_file_data_bb(c);
    c->should_update_play_time = true;
  } else if (!is_pre_v1(c->version())) {
    // send_get_player_info is required to differentiate Ep3 from Ep3 NTE. We send it early in the login procedure
    // because the contents of the card list update and the tournament entry depend on this difference.
    co_await send_get_player_info(c, false);
  }

  if (is_ep3(c->version())) {
    send_ep3_rank_update(c);
    if (!c->check_flag(Client::Flag::HAS_EP3_CARD_DEFS)) {
      send_ep3_card_list_update(c);
      c->set_flag(Client::Flag::HAS_EP3_CARD_DEFS);
    }
    if ((c->version() != Version::GC_EP3_NTE) && !c->check_flag(Client::Flag::HAS_EP3_MEDIA_UPDATES)) {
      for (const auto& banner : c->s->data->ep3_lobby_banners) {
        send_ep3_media_update(c, banner.type, banner.which, banner.data);
        c->set_flag(Client::Flag::HAS_EP3_MEDIA_UPDATES);
      }
    }
    c->s->ep3_tournament_index->link_client(c);
  }

  if (c->preferred_lobby_id >= 0) {
    c->s->add_client_to_available_lobby(c, true);
    if (c->require_lobby()->is_game()) {
      c->set_flag(Client::Flag::LOADING);
      c->log.info_f("LOADING flag set");
    }
  } else if (c->s->data->welcome_message.empty() ||
      c->check_flag(Client::Flag::NO_D6) ||
      !c->check_flag(Client::Flag::AT_WELCOME_MESSAGE)) {
    c->clear_flag(Client::Flag::AT_WELCOME_MESSAGE);
    send_main_menu(c);
  } else {
    send_message_box(c, c->s->data->welcome_message);
  }
  co_return;
}

static asio::awaitable<void> on_login_complete(std::shared_ptr<Client> c) {
  c->convert_account_to_temporary_if_nte();

  if (!is_v4(c->version())) {
    send_set_guild_card_number(c);
  }

  if (c->check_flag(Client::Flag::CAN_RECEIVE_ENABLE_B2_QUEST) &&
      (!c->check_flag(Client::Flag::HAS_SEND_FUNCTION_CALL) ||
          !c->check_flag(Client::Flag::SEND_FUNCTION_CALL_ACTUALLY_RUNS_CODE))) {
    std::shared_ptr<const Quest> q;
    try {
      int64_t quest_num = c->s->data->enable_send_function_call_quest_numbers.at(c->specific_version);
      c->log.info_f("Using quest number {} for specific version {:08X}", quest_num, c->specific_version);
      q = c->s->data->quest_index->get(quest_num);
    } catch (const std::out_of_range&) {
    }
    if (!q) {
      c->log.info_f("There is no quest to enable server function calls for specific version {:08X}", c->specific_version);
    } else {
      const auto* var = q->find_variant(c->version(), Language::ENGLISH);
      if (!var) {
        c->log.info_f("Quest {} to enable server function calls for specific version {:08X} does not have an appropriate language version", q->gmeta.quest_number, c->specific_version);
      } else {
        c->set_flag(Client::Flag::HAS_SEND_FUNCTION_CALL);
        c->set_flag(Client::Flag::SEND_FUNCTION_CALL_ACTUALLY_RUNS_CODE);
        c->set_flag(Client::Flag::SEND_FUNCTION_CALL_NO_CACHE_PATCH);
        c->set_flag(Client::Flag::AWAITING_ENABLE_B2_QUEST);
        send_quest_variant(c, q, *var);
      }
    }
  }

  // TODO: It'd be nice to use response_futures to wait for the eventual 84 command instead of using flags and calling
  // start_login_server_procedure in on_84 too.
  if (!c->check_flag(Client::Flag::AWAITING_ENABLE_B2_QUEST)) {
    co_await start_login_server_procedure(c);
  }
}

static asio::awaitable<void> enable_save_if_needed(std::shared_ptr<Client> c) {
  if (c->enable_save_promise) {
    throw std::logic_error("Enable save promise is already present");
  }
  if (!c->channel->connected()) {
    throw std::runtime_error("Client has already disconnected");
  }

  if (c->check_flag(Client::Flag::SHOULD_SEND_ENABLE_SAVE)) {
    c->set_flag(Client::Flag::SAVE_ENABLED);
    c->clear_flag(Client::Flag::SHOULD_SEND_ENABLE_SAVE);
    // DC NTE and 11/2000 crash if they receive 97, so we do nothing on those versions
    if (!is_pre_v1(c->version())) {
      send_command(c, 0x97, 0x01);
      auto promise = std::make_shared<AsyncPromise<void>>();
      c->enable_save_promise = promise;
      co_await promise->get();
    }
  }
}

asio::awaitable<void> start_proxy_session(std::shared_ptr<Client> c, const std::string& host, uint16_t port, bool use_persistent_config) {
  if (c->proxy_session) {
    throw std::logic_error("cannot start a proxy session while one is already active");
  }

  // We don't send any preamble commands for BB clients since proxy sessions are created at connection time instead of
  // during the main session
  if (!is_patch(c->version()) && !is_v4(c->version())) {
    if (!c->login) {
      throw std::logic_error("Cannot start proxy session with preamble on logged-out client");
    }
    co_await send_auto_patches_if_needed(c);
    co_await enable_save_if_needed(c);
  }

  if (!c->can_use_chat_commands()) {
    c->clear_flag(Client::Flag::PROXY_CHAT_COMMANDS_ENABLED);
  }
  if (!c->s->data->proxy_allow_save_files) {
    c->clear_flag(Client::Flag::PROXY_SAVE_FILES);
  }

  std::string netloc_str = std::format("{}:{}", host, port);
  c->log.info_f("Connecting to {}", netloc_str);
  std::unique_ptr<asio::ip::tcp::socket> sock;
  try {
    sock = std::make_unique<asio::ip::tcp::socket>(co_await async_connect_tcp(host, port));
  } catch (const std::exception& e) {
    auto msg = std::format("Failed to connect to\n{}\n\n{}", netloc_str, e.what());
    if (is_patch(c->version()) || is_v4(c->version())) {
      send_message_box(c, msg);
    } else {
      send_ship_info(c, msg);
    }
  }

  if (!sock) {
    if (is_patch(c->version()) || is_v4(c->version())) {
      c->channel->disconnect();
    } else {
      send_proxy_destinations_menu(c);
    }
  } else {
    // Get persistent config if available
    ProxySession::PersistentConfig* pc = nullptr;
    if (use_persistent_config) {
      try {
        pc = &c->s->proxy_persistent_configs.at(c->login->account->account_id);
        if (pc->expire_timer) {
          pc->expire_timer->cancel();
          pc->expire_timer.reset();
        }
        c->log.info_f("Found persistent config for proxy session");
      } catch (const std::out_of_range&) {
        c->log.info_f("No persistent config exists for proxy session");
      }
    }

    std::shared_ptr<Channel> channel = SocketChannel::create(
        c->s->io_context,
        std::move(sock),
        c->channel->version,
        c->channel->language,
        std::format("C-{} proxy remote server at {}", c->id, netloc_str),
        phosg::TerminalFormat::FG_YELLOW,
        phosg::TerminalFormat::FG_RED,
        false,
        c->s->data->censor_credentials);
    c->proxy_session = std::make_shared<ProxySession>(channel, pc);

    if (c->version() == Version::GC_EP3) {
      send_ep3_media_update(c, 4, 0, "");
      c->clear_flag(Client::Flag::HAS_EP3_MEDIA_UPDATES);
      c->proxy_session->suppress_next_ep3_media_update_confirmation = true;
    }
    send_change_event(c, 0x00);

    c->log.info_f("Server channel connected");
    asio::co_spawn(*c->s->io_context, handle_proxy_server_commands(c, c->proxy_session, channel), asio::detached);
  }
}

asio::awaitable<void> end_proxy_session(std::shared_ptr<Client> c, const std::string& error_message) {
  if (!c->proxy_session) {
    co_return;
  }

  // Set expiration timer for persistent config
  try {
    auto& pc = c->s->proxy_persistent_configs.at(c->login->account->account_id);
    pc.expire_timer = std::make_unique<asio::steady_timer>(*c->s->io_context);
    pc.expire_timer->expires_after(std::chrono::seconds(30));
    pc.expire_timer->async_wait([s = c->s, account_id = c->login->account->account_id](std::error_code ec) -> void {
      if (!ec) {
        server_log.info_f("Deleting proxy persistent config for account {:08X}", account_id);
        s->proxy_persistent_configs.erase(account_id);
      }
    });
  } catch (const std::out_of_range&) {
  }

  // Delete all the other players
  for (size_t x = 0; x < c->proxy_session->lobby_players.size(); x++) {
    if (c->proxy_session->lobby_players[x].guild_card_number == 0) {
      continue;
    }
    uint8_t leaving_id = x;
    uint8_t leader_id = c->lobby_client_id;
    S_LeaveLobby_66_69_Ep3_E9 cmd = {leaving_id, leader_id, 1, 0};
    c->channel->send(c->proxy_session->is_in_game ? 0x66 : 0x69, leaving_id, &cmd, sizeof(cmd));
  }

  bool is_in_game = c->proxy_session->is_in_game;
  c->proxy_session->server_channel->disconnect();
  c->proxy_session.reset();

  if (is_v4(c->version())) {
    c->channel->disconnect();
    co_return;
  }

  if (is_in_game) {
    std::string msg = std::format("You cannot return\nto $C6{}$C7\nwhile in a game.\n\n{}",
        c->s->data->name, error_message);
    send_ship_info(c, msg);
    c->channel->disconnect();
  } else {
    std::string msg = std::format("You\'ve returned to\n$C6{}$C7\n\n{}", c->s->data->name, error_message);
    send_ship_info(c, msg);
    co_await start_login_server_procedure(c);
  }
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

static void on_02_U(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);
  c->channel->send(0x04, 0x00); // This requests the user's login information
}

static asio::awaitable<void> on_04_U(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = msg.check_size_t<C_Login_Patch_04>();

  c->username = cmd.username.decode();
  c->password = cmd.password.decode();
  c->email_address = cmd.email_address.decode();

  // There are 3 cases here:
  // - No login information at all: just proceed without checking credentials
  // - Username: check that account exists if allow_unregistered_users is off
  // - Username and password: call verify_bb
  uint8_t result_code = 0x00;
  if (!c->username.empty() && !c->password.empty()) {
    try {
      c->s->account_index->from_bb_credentials(c->username, &c->password, false);
    } catch (const AccountIndex::incorrect_password& e) {
      result_code = 0x03;
    } catch (const AccountIndex::missing_account& e) {
      if (!c->s->data->allow_unregistered_users) {
        result_code = 0x08;
      }
    }
  } else if (!c->username.empty() && !c->s->data->allow_unregistered_users) {
    try {
      c->s->account_index->from_bb_credentials(c->username, nullptr, false);
    } catch (const AccountIndex::missing_account& e) {
      result_code = 0x08;
    }
  }
  if (result_code) {
    c->channel->send(0x15, result_code);
    c->channel->disconnect();
    co_return;
  }

  // Switch to proxy session if there's a destination configured
  if (is_patch(c->version()) && c->s->data->proxy_destination_patch.has_value()) {
    const auto& [host, port] = *c->s->data->proxy_destination_patch;
    co_await start_proxy_session(c, host, port, false);

  } else if (c->patch_checksum_requests_sent) {
    throw std::runtime_error("checksum requests have already been sent");

  } else {
    c->patch_checksum_requests_sent = true;

    // No proxy destination; continue with normal patch logic
    bool is_bb = (c->version() == Version::BB_PATCH);
    const std::string& message = is_bb ? c->s->data->bb_patch_server_message : c->s->data->pc_patch_server_message;
    if (!message.empty()) {
      send_message_box(c, message);
    }

    auto index = is_bb ? c->s->data->bb_patch_file_index : c->s->data->pc_patch_file_index;
    if (index.get()) {
      c->channel->send(0x0B, 0x00); // Start patch session; go to root directory

      std::vector<std::string> path_directories;
      for (const auto& file : index->all_files()) {
        send_patch_change_to_directory(c, path_directories, file->path_directories);

        S_FileChecksumRequest_Patch_0C req = {c->patch_file_checksum_requests.size(), {file->name, Language::ENGLISH}};
        c->channel->send(0x0C, 0x00, req);
        c->patch_file_checksum_requests.emplace_back(file);
      }
      send_patch_change_to_directory(c, path_directories, {});

      c->channel->send(0x0D, 0x00); // End of checksum requests

    } else {
      // No patch index present: just do something that will satisfy the client without actually checking or
      // downloading any files
      send_patch_enter_directory(c, ".");
      send_patch_enter_directory(c, "data");
      send_patch_enter_directory(c, "scene");
      c->channel->send(0x0A, 0x00);
      c->channel->send(0x0A, 0x00);
      c->channel->send(0x0A, 0x00);
      c->channel->send(0x12, 0x00);
    }
  }
}

void on_0F_U(std::shared_ptr<Client> c, Channel::Message& msg) {
  auto& cmd = msg.check_size_t<C_FileInformation_Patch_0F>();
  auto& req = c->patch_file_checksum_requests.at(cmd.request_id);
  req.crc32 = cmd.checksum;
  req.size = cmd.size;
  req.response_received = true;
}

void on_10_U(std::shared_ptr<Client> c, Channel::Message&) {
  if (c->patch_checksum_responses_received) {
    throw std::runtime_error("checksum responses have already been received");
  }
  c->patch_checksum_responses_received = true;

  S_StartFileDownloads_Patch_11 start_cmd = {0, 0};
  for (const auto& req : c->patch_file_checksum_requests) {
    if (!req.response_received) {
      throw std::runtime_error("client did not respond to checksum request");
    }
    if (req.needs_update()) {
      c->log.info_f("File {} needs update (CRC: {:08X}/{:08X}, size: {}/{})",
          req.file->name, req.file->crc32, req.crc32, req.file->size, req.size);
      start_cmd.total_bytes += req.file->size;
      start_cmd.num_files++;
    } else {
      c->log.info_f("File {} is up to date", req.file->name);
    }
  }

  if (start_cmd.num_files) {
    c->channel->send(0x11, 0x00, start_cmd);
    std::vector<std::string> path_directories;
    for (const auto& req : c->patch_file_checksum_requests) {
      if (req.needs_update()) {
        send_patch_change_to_directory(c, path_directories, req.file->path_directories);

        S_OpenFile_Patch_06 open_cmd = {0, req.file->size, {req.file->name, Language::ENGLISH}};
        c->channel->send(0x06, 0x00, open_cmd);

        for (size_t x = 0; x < req.file->chunk_crcs.size(); x++) {
          auto data = req.file->load_data();
          size_t chunk_size = std::min<uint32_t>(req.file->size - (x * PatchFileIndex::CHUNK_SIZE), PatchFileIndex::CHUNK_SIZE);

          std::vector<std::pair<const void*, size_t>> blocks;
          S_WriteFileHeader_Patch_07 cmd_header = {x, req.file->chunk_crcs[x], chunk_size};
          blocks.emplace_back(&cmd_header, sizeof(cmd_header));
          blocks.emplace_back(data->data() + (x * PatchFileIndex::CHUNK_SIZE), chunk_size);
          c->channel->send(0x07, 0x00, blocks);
        }

        S_CloseCurrentFile_Patch_08 close_cmd = {0};
        c->channel->send(0x08, 0x00, close_cmd);
      }
    }
    send_patch_change_to_directory(c, path_directories, {});
  }

  c->channel->send(0x12, 0x00);
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

static void on_1D(std::shared_ptr<Client> c, Channel::Message&) {
  if (c->ping_start_time) {
    uint64_t ping_usecs = phosg::now() - c->ping_start_time;
    c->ping_start_time = 0;
    double ping_ms = static_cast<double>(ping_usecs) / 1000.0;
    send_text_message_fmt(c, "To server: {:g}ms", ping_ms);
  }

  // See the comment on the 6x6D command in CommandFormats.hh to understand why we do this.
  if (c->game_join_command_queue) {
    c->log.info_f("Sending {} queued command(s)", c->game_join_command_queue->size());
    while (!c->game_join_command_queue->empty()) {
      const auto& cmd = c->game_join_command_queue->front();
      send_command(c, cmd.command, cmd.flag, cmd.data);
      c->game_join_command_queue->pop_front();
    }
    c->game_join_command_queue.reset();
  }

  if (!is_ep3(c->version())) {
    if (c->check_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_ITEM_STATE)) {
      c->clear_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_ITEM_STATE);
      send_game_item_state(c); // 6x6D
    }
    if (c->check_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_OBJECT_STATE)) {
      c->clear_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_OBJECT_STATE);
      send_game_object_state(c); // 6x6C
    }
    if (c->check_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_ENEMY_AND_SET_STATE)) {
      c->clear_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_ENEMY_AND_SET_STATE);
      send_game_enemy_state(c); // 6x6B
      send_game_set_state(c); // 6x6E
    }
  }
  if (c->check_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_FLAG_STATE)) {
    c->clear_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_FLAG_STATE);
    send_game_flag_state(c); // 6x6F
  }
  if (c->check_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_PLAYER_STATES)) {
    c->clear_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_PLAYER_STATES);
    auto l = c->require_lobby();
    if (l->is_game()) {
      for (const auto& lc : l->iter_clients_except(c)) {
        // If we haven't received a 6x70 from this client, maybe they're VERY far behind and will still send it, or
        // maybe they'll time out and be disconnected soon - either way, we shouldn't fail if it's missing.
        if (lc->last_reported_6x70) {
          send_game_player_state(c, lc, true); // 6x70
        }
      }
    }
  }
}

static void on_05_XB(std::shared_ptr<Client> c, Channel::Message&) {
  // The Xbox Live service doesn't close the TCP connection when the player chooses Quit Game, so we manually
  // disconnect the client when they send this command instead. We could let the idle timeout take care of it, but this
  // is cleaner overall.
  c->channel->disconnect();
}

static void set_console_client_flags(std::shared_ptr<Client> c, uint32_t sub_version) {
  if (c->channel->crypt_in->type() == PSOEncryption::Type::V2) {
    if (sub_version <= 0x24) {
      c->channel->version = Version::DC_V1;
      c->log.info_f("Game version changed to DC_V1");
      if (specific_version_is_indeterminate(c->specific_version) ||
          (c->specific_version == SPECIFIC_VERSION_DC_11_2000_PROTOTYPE)) {
        c->set_specific_version(SPECIFIC_VERSION_DC_V1_INDETERMINATE);
      }
    } else if (sub_version <= 0x28) {
      c->channel->version = Version::DC_V2;
      c->log.info_f("Game version changed to DC_V2");
      if (specific_version_is_indeterminate(c->specific_version)) {
        c->set_specific_version(SPECIFIC_VERSION_DC_V2_INDETERMINATE);
      }
    } else if (is_v3(c->version())) {
      c->channel->version = Version::GC_NTE;
      c->log.info_f("Game version changed to GC_NTE");
      c->set_specific_version(SPECIFIC_VERSION_GC_NTE);
    }
  } else {
    if (sub_version >= 0x40 && !is_ep3(c->version())) {
      c->channel->version = Version::GC_EP3;
      c->log.info_f("Game version changed to GC_EP3");
      if (specific_version_is_indeterminate(c->specific_version)) {
        c->set_specific_version(SPECIFIC_VERSION_GC_EP3_INDETERMINATE);
      }
    }
  }
  c->set_flags_for_version(c->version(), sub_version);
  c->sub_version = sub_version;
  if (specific_version_is_indeterminate(c->specific_version)) {
    c->set_specific_version(default_specific_version_for_version(c->version(), sub_version, c->enabled_flags));
  }
}

static void on_DB_GC(std::shared_ptr<Client> c, Channel::Message& msg) {
  if (c->channel->crypt_in->type() == PSOEncryption::Type::V2) {
    throw std::runtime_error("GC trial edition client sent V3 verify account command");
  }

  const auto& cmd = check_size_t<C_VerifyAccount_V3_DB>(msg.data);
  c->v1_serial_number = cmd.v1_serial_number.decode();
  c->v1_access_key = cmd.v1_access_key.decode();
  c->serial_number = cmd.serial_number.decode();
  c->access_key = cmd.access_key.decode();
  c->hardware_id = cmd.hardware_id;
  c->serial_number2 = cmd.serial_number2.decode();
  c->access_key2 = cmd.access_key2.decode();
  c->password = cmd.password.decode();
  set_console_client_flags(c, cmd.sub_version);

  uint32_t serial_number = stoul(c->serial_number, nullptr, 16);
  try {
    c->set_login(c->s->account_index->from_gc_credentials(
        serial_number, c->access_key, &c->password, "", c->s->data->allow_unregistered_users));
    send_command(c, 0x9A, 0x02);
  } catch (const AccountIndex::no_username& e) {
    c->log.info_f("Login failed (no username)");
    send_command(c, 0x9A, 0x03);
  } catch (const AccountIndex::incorrect_access_key& e) {
    c->log.info_f("Login failed (incorrect access key)");
    send_command(c, 0x9A, 0x03);
  } catch (const AccountIndex::incorrect_password& e) {
    c->log.info_f("Login failed (incorrect password)");
    send_command(c, 0x9A, 0x01);
  } catch (const AccountIndex::missing_account& e) {
    c->log.info_f("Login failed (missing account)");
    send_command(c, 0x9A, 0x04);
  } catch (const AccountIndex::account_banned& e) {
    c->log.info_f("Login failed (account banned)");
    send_command(c, 0x9A, 0x0F);
  }

  if (!c->login) {
    c->channel->disconnect();
  }
}

static void on_DB_XB(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_t<C_VerifyAccount_V3_DB>(msg.data);
  // Just like on GC, the XBox client sends DB in response to 17. But Insignia's proxy never sends DB to the remote
  // server, so we'll only see this command from an Xbox client if it's connected through a different Xbox Live
  // implementation. Unfortunately, we can't verify the account yet - we need the account ID, which isn't in this
  // command and is sent later in the 9E command. To make the client send 9E (which will actually perform the
  // credential checks and log the client in), we unconditionally send 9A 02 here.
  send_command(c, 0x9A, 0x02);
}

static void on_88_DCNTE(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_Login_DCNTE_88>(msg.data);
  c->serial_number = cmd.serial_number.decode();
  c->access_key = cmd.access_key.decode();
  c->channel->version = Version::DC_NTE;
  c->set_specific_version(SPECIFIC_VERSION_DC_NTE);
  c->set_flags_for_version(c->version(), -1);
  c->log.info_f("Game version changed to DC_NTE");

  try {
    c->set_login(c->s->account_index->from_dc_nte_credentials(
        c->serial_number, c->access_key, c->s->data->allow_unregistered_users));
    send_command(c, 0x88, 0x00);
  } catch (const AccountIndex::no_username& e) {
    c->log.info_f("Login failed (no username)");
    send_message_box(c, "Incorrect serial number");
  } catch (const AccountIndex::incorrect_access_key& e) {
    c->log.info_f("Login failed (incorrect access key)");
    send_message_box(c, "Incorrect access key");
  } catch (const AccountIndex::missing_account& e) {
    c->log.info_f("Login failed (missing account)");
    send_message_box(c, "Incorrect serial number");
  } catch (const AccountIndex::account_banned& e) {
    c->log.info_f("Login failed (account banned)");
    send_message_box(c, "Account is banned");
  }

  if (!c->login) {
    c->channel->disconnect();
  }
}

static asio::awaitable<void> on_8B_DCNTE(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_Login_DCNTE_8B>(msg.data, sizeof(C_LoginExtended_DCNTE_8B));
  c->channel->version = Version::DC_NTE;
  c->hardware_id = cmd.hardware_id;
  c->sub_version = cmd.sub_version;
  c->channel->language = cmd.language;
  c->serial_number = cmd.serial_number.decode();
  c->access_key = cmd.access_key.decode();
  c->username = cmd.username.decode();
  c->password = cmd.password.decode();
  c->login_character_name = cmd.login_character_name.decode();
  c->set_flags_for_version(c->version(), c->sub_version);
  c->set_specific_version(SPECIFIC_VERSION_DC_NTE);
  c->log.info_f("Game version changed to DC_NTE");

  try {
    c->set_login(c->s->account_index->from_dc_nte_credentials(
        c->serial_number, c->access_key, c->s->data->allow_unregistered_users));
  } catch (const AccountIndex::no_username& e) {
    c->log.info_f("Login failed (no username)");
    send_message_box(c, "Incorrect serial number");
  } catch (const AccountIndex::incorrect_access_key& e) {
    c->log.info_f("Login failed (incorrect access key)");
    send_message_box(c, "Incorrect access key");
  } catch (const AccountIndex::missing_account& e) {
    c->log.info_f("Login failed (missing account)");
    send_message_box(c, "Incorrect serial number");
  } catch (const AccountIndex::account_banned& e) {
    c->log.info_f("Login failed (account banned)");
    send_message_box(c, "Account is banned");
  }

  if (!c->login) {
    c->channel->disconnect();
  } else {
    if (cmd.is_extended) {
      const auto& ext_cmd = check_size_t<C_LoginExtended_DCNTE_8B>(msg.data);
      if (ext_cmd.extension.lobby_refs[0].menu_id == MenuID::LOBBY) {
        c->preferred_lobby_id = ext_cmd.extension.lobby_refs[0].item_id;
      }
    }
    co_await on_login_complete(c);
  }
}

static void on_90_DC(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_LoginV1_DC_PC_V3_90>(msg.data, 0xFFFF);
  c->serial_number = cmd.serial_number.decode();
  c->access_key = cmd.access_key.decode();
  c->channel->version = Version::DC_V1;
  // This command's size isn't a multiple of 4, and we can use this to distinguish 1OJ3 from other DC versions, but
  // that can only happen later when we receive the sub_version. So for now, just set a flag to keep track of it
  if (msg.data.size() == sizeof(C_LoginV1_DC_PC_V3_90)) {
    c->log.info_f("Received short 90 command; this is JP v1 or a prototype");
    c->set_flag(Client::Flag::RECEIVED_SHORT_LOGIN_DC);
  }
  c->set_flags_for_version(c->version(), -1);
  if (specific_version_is_indeterminate(c->specific_version) ||
      (c->specific_version == SPECIFIC_VERSION_DC_11_2000_PROTOTYPE)) {
    c->set_specific_version(SPECIFIC_VERSION_DC_V1_INDETERMINATE);
  }
  c->log.info_f("Game version changed to DC_V1");

  uint32_t serial_number = 0;
  try {
    if (c->serial_number.size() > 8 || c->access_key.size() > 8) {
      c->set_login(c->s->account_index->from_dc_nte_credentials(
          c->serial_number, c->access_key, c->s->data->allow_unregistered_users));
    } else {
      serial_number = stoull(c->serial_number, nullptr, 16);
      c->set_login(c->s->account_index->from_dc_credentials(
          serial_number, c->access_key, "", c->s->data->allow_unregistered_users));
    }
    if (c->log.should_log(phosg::LogLevel::L_INFO)) {
      c->log.info_f("Received login: {}", c->login->str());
    }
    send_command(c, 0x90, 0x01);

  } catch (const AccountIndex::no_username& e) {
    c->log.info_f("Login failed (no username)");
    send_command(c, 0x90, 0x03);
  } catch (const AccountIndex::incorrect_access_key& e) {
    c->log.info_f("Login failed (incorrect access key)");
    send_command(c, 0x90, 0x03);
  } catch (const AccountIndex::missing_account& e) {
    c->log.info_f("Login failed (no account)");
    send_command(c, 0x90, 0x03);
  } catch (const AccountIndex::account_banned& e) {
    c->log.info_f("Login failed (account banned)");
    send_command(c, 0x90, 0x0F);
  }
  if (!c->login) {
    c->channel->disconnect();
  }
}

static void on_92_DC(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_RegisterV1_DC_92>(msg.data);
  c->hardware_id = cmd.hardware_id;
  c->channel->language = cmd.language;
  c->serial_number2 = cmd.serial_number2.decode();
  c->access_key2 = cmd.access_key2.decode();
  c->email_address = cmd.email_address.decode();
  // It appears that in response to 90 01, 11/2000 sends 93 rather than 92, so we use the presence of a 92 command to
  // determine that the client is actually DCv1 and not the prototype.
  c->set_flag(Client::Flag::CHECKED_FOR_DC_V1_PROTOTYPE);
  c->channel->version = Version::DC_V1;
  if (specific_version_is_indeterminate(c->specific_version) ||
      (c->specific_version == SPECIFIC_VERSION_DC_11_2000_PROTOTYPE)) {
    c->set_specific_version(SPECIFIC_VERSION_DC_V1_INDETERMINATE);
  }
  set_console_client_flags(c, cmd.sub_version);
  c->log.info_f("Game version changed to DC_V1");
  send_command(c, 0x92, 0x01);
}

static asio::awaitable<void> on_93_DC(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_LoginV1_DC_93>(msg.data, sizeof(C_LoginExtendedV1_DC_93));
  c->hardware_id = cmd.hardware_id;
  c->channel->language = cmd.language;
  c->serial_number = cmd.serial_number.decode();
  c->access_key = cmd.access_key.decode();
  c->serial_number2 = cmd.serial_number2.decode();
  c->access_key2 = cmd.access_key2.decode();
  c->login_character_name = cmd.login_character_name.decode();
  if (!c->check_flag(Client::Flag::CHECKED_FOR_DC_V1_PROTOTYPE)) {
    set_console_client_flags(c, cmd.sub_version);
  }

  uint32_t serial_number = 0;
  try {
    if (c->serial_number.size() > 8 || c->access_key.size() > 8) {
      c->set_login(c->s->account_index->from_dc_nte_credentials(
          c->serial_number, c->access_key, c->s->data->allow_unregistered_users));
    } else {
      serial_number = stoull(c->serial_number, nullptr, 16);
      c->set_login(c->s->account_index->from_dc_credentials(
          serial_number, c->access_key, c->login_character_name, c->s->data->allow_unregistered_users));
    }
    if (c->log.should_log(phosg::LogLevel::L_INFO)) {
      c->log.info_f("Login: {}", c->login->str());
    }

  } catch (const AccountIndex::no_username& e) {
    c->log.info_f("Login failed (no username)");
    send_message_box(c, "Incorrect serial number");
  } catch (const AccountIndex::incorrect_access_key& e) {
    c->log.info_f("Login failed (incorrect access key)");
    send_message_box(c, "Incorrect access key");
  } catch (const AccountIndex::missing_account& e) {
    c->log.info_f("Login failed (no account)");
    send_message_box(c, "Incorrect serial number");
  } catch (const AccountIndex::account_banned& e) {
    c->log.info_f("Login failed (account banned)");
    send_message_box(c, "Account is banned");
  }
  if (!c->login) {
    c->channel->disconnect();
    co_return;
  }

  if (cmd.is_extended) {
    const auto& ext_cmd = check_size_t<C_LoginExtendedV1_DC_93>(msg.data);
    if (ext_cmd.extension.lobby_refs[0].menu_id == MenuID::LOBBY) {
      c->preferred_lobby_id = ext_cmd.extension.lobby_refs[0].item_id;
    }
  }

  // The first time we receive a 93 from a DC client, we set this flag and send a 92. The IS_DC_V1_PROTOTYPE flag will
  // be removed if the client sends a 92 command (which it seems the prototype never does). This is why we always
  // respond with 90 01 here - that's the only case where actual DCv1 sends a 92 command. The IS_DC_V1_PROTOTYPE flag
  // will be removed if the client does indeed send a 92.
  if (!c->check_flag(Client::Flag::CHECKED_FOR_DC_V1_PROTOTYPE)) {
    send_command(c, 0x90, 0x01);
    c->set_flag(Client::Flag::CHECKED_FOR_DC_V1_PROTOTYPE);
    c->channel->version = Version::DC_11_2000;
    if (specific_version_is_indeterminate(c->specific_version)) {
      c->set_specific_version(SPECIFIC_VERSION_DC_11_2000_PROTOTYPE);
    }
    c->log.info_f("Game version changed to DC_11_2000 (will be changed to V1 if 92 is received)");
  } else {
    co_await on_login_complete(c);
  }
}

static void on_9A(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_Login_DC_PC_V3_9A>(msg.data);
  c->v1_serial_number = cmd.v1_serial_number.decode();
  c->v1_access_key = cmd.v1_access_key.decode();
  c->serial_number = cmd.serial_number.decode();
  c->access_key = cmd.access_key.decode();
  c->serial_number2 = cmd.serial_number2.decode();
  c->access_key2 = cmd.access_key2.decode();
  c->email_address = cmd.email_address.decode();
  set_console_client_flags(c, cmd.sub_version);

  try {
    switch (c->version()) {
      case Version::DC_V2: {
        uint32_t serial_number = stoul(c->serial_number, nullptr, 16);
        c->set_login(c->s->account_index->from_dc_credentials(
            serial_number, c->access_key, "", c->s->data->allow_unregistered_users));
        if (c->log.should_log(phosg::LogLevel::L_INFO)) {
          c->log.info_f("Login: {}", c->login->str());
        }
        break;
      }
      case Version::PC_NTE:
      case Version::PC_V2: {
        if ((c->sub_version == 0x29) &&
            c->v1_serial_number.empty() &&
            c->v1_access_key.empty() &&
            c->serial_number.empty() &&
            c->access_key.empty() &&
            c->serial_number2.empty() &&
            c->access_key2.empty() &&
            c->email_address.empty()) {
          c->channel->version = Version::PC_NTE;
          c->log.info_f("Changed client version to PC_NTE");
          c->set_login(c->s->account_index->from_pc_nte_credentials(
              cmd.guild_card_number, c->s->data->allow_unregistered_users && c->s->data->allow_pc_nte));
        } else {
          uint32_t serial_number = stoul(cmd.serial_number.decode(), nullptr, 16);
          c->set_login(c->s->account_index->from_pc_credentials(
              serial_number, c->access_key, "", c->s->data->allow_unregistered_users));
        }
        break;
      }
      case Version::GC_NTE:
      case Version::GC_V3:
      case Version::GC_EP3_NTE:
      case Version::GC_EP3: {
        uint32_t serial_number = stoul(c->serial_number, nullptr, 16);
        // On V3, the client should have sent a DB command containing the password already, which should have created
        // an account if needed. So if no account exists at this point, disconnect the client even if unregistered
        // users are allowed.
        c->set_login(c->s->account_index->from_gc_credentials(serial_number, c->access_key, nullptr, "", false));
        break;
      }
      default:
        throw std::runtime_error("unsupported versioned command");
    }
    send_command(c, 0x9A, 0x02);

  } catch (const AccountIndex::no_username& e) {
    c->log.info_f("Login failed (no username)");
    send_command(c, 0x9A, 0x03);
  } catch (const AccountIndex::incorrect_access_key& e) {
    c->log.info_f("Login failed (incorrect access key)");
    send_command(c, 0x9A, 0x03);
  } catch (const AccountIndex::incorrect_password& e) {
    c->log.info_f("Login failed (incorrect password)");
    send_command(c, 0x9A, 0x01);
  } catch (const AccountIndex::missing_account& e) {
    c->log.info_f("Login failed (missing account)");
    send_command(c, 0x9A, 0x03);
  } catch (const AccountIndex::account_banned& e) {
    c->log.info_f("Login failed (account banned)");
    send_command(c, 0x9A, 0x0F);
  }

  if (!c->login) {
    c->channel->disconnect();
  }
}

static void on_9C(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_Register_DC_PC_V3_9C>(msg.data);

  c->channel->language = cmd.language;
  c->hardware_id = cmd.hardware_id;
  set_console_client_flags(c, cmd.sub_version);

  uint32_t serial_number = stoul(cmd.serial_number.decode(), nullptr, 16);
  try {
    switch (c->version()) {
      case Version::DC_V2:
        c->set_login(c->s->account_index->from_dc_credentials(serial_number, cmd.access_key.decode(), "", false));
        break;
      case Version::PC_V2:
        c->set_login(c->s->account_index->from_pc_credentials(serial_number, cmd.access_key.decode(), "", false));
        break;
      case Version::GC_NTE:
      case Version::GC_V3:
      case Version::GC_EP3_NTE:
      case Version::GC_EP3: {
        std::string password = cmd.password.decode();
        c->set_login(c->s->account_index->from_gc_credentials(serial_number, cmd.access_key.decode(), &password, "", false));
        break;
      }
      default:
        // TODO: PC_NTE can probably send 9C, but due to the way we've implemented PC_NTE's login sequence, it never
        // should send 9C.
        throw std::logic_error("unsupported versioned command");
    }
    send_command(c, 0x9C, 0x01);

  } catch (const AccountIndex::no_username& e) {
    c->log.info_f("Login failed (no username)");
    send_message_box(c, "Incorrect serial number");
  } catch (const AccountIndex::incorrect_password& e) {
    c->log.info_f("Login failed (incorrect password)");
    send_command(c, 0x9C, 0x00);
  } catch (const AccountIndex::missing_account& e) {
    c->log.info_f("Login failed (missing account)");
    send_command(c, 0x9C, 0x00);
  } catch (const AccountIndex::account_banned& e) {
    c->log.info_f("Login failed (account banned)");
    send_message_box(c, "Account is banned");
  }
  if (!c->login) {
    c->channel->disconnect();
  }
}

static asio::awaitable<void> on_9D_9E(std::shared_ptr<Client> c, Channel::Message& msg) {
  const C_Login_DC_PC_GC_9D* base_cmd;

  if (msg.command == 0x9D) {
    base_cmd = &check_size_t<C_Login_DC_PC_GC_9D>(msg.data, sizeof(C_LoginExtended_PC_9D));
    if (base_cmd->is_extended) {
      if ((c->version() == Version::PC_NTE) || (c->version() == Version::PC_V2)) {
        const auto& cmd = check_size_t<C_LoginExtended_PC_9D>(msg.data);
        if (cmd.extension.lobby_refs[0].menu_id == MenuID::LOBBY) {
          c->preferred_lobby_id = cmd.extension.lobby_refs[0].item_id;
        }
      } else {
        const auto& cmd = check_size_t<C_LoginExtended_DC_GC_9D>(msg.data);
        if (cmd.extension.lobby_refs[0].menu_id == MenuID::LOBBY) {
          c->preferred_lobby_id = cmd.extension.lobby_refs[0].item_id;
        }
      }
    }

  } else if (msg.command == 0x9E) {
    auto handle_cmd = [&]<typename BaseCmdT, typename ExtendedCmdT>() {
      const auto& cmd = check_size_t<BaseCmdT>(msg.data, sizeof(ExtendedCmdT));
      base_cmd = &cmd;
      if (cmd.is_extended) {
        const auto& cmd = check_size_t<ExtendedCmdT>(msg.data);
        if (cmd.extension.lobby_refs[0].menu_id == MenuID::LOBBY) {
          c->preferred_lobby_id = cmd.extension.lobby_refs[0].item_id;
        }
      }
    };
    if (is_v3(c->version())) {
      handle_cmd.template operator()<C_Login_PC_GC_9E, C_LoginExtended_GC_9E>();
      c->set_flag(Client::Flag::AT_WELCOME_MESSAGE);
    } else {
      handle_cmd.template operator()<C_Login_PC_GC_9E, C_LoginExtended_PC_9E>();
    }

  } else {
    throw std::logic_error("9D/9E handler called for incorrect command");
  }

  c->hardware_id = base_cmd->hardware_id;
  c->channel->language = base_cmd->language;
  c->v1_serial_number = base_cmd->v1_serial_number.decode();
  c->v1_access_key = base_cmd->v1_access_key.decode();
  c->serial_number = base_cmd->serial_number.decode();
  c->access_key = base_cmd->access_key.decode();
  c->serial_number2 = base_cmd->serial_number2.decode();
  c->access_key2 = base_cmd->access_key2.decode();
  c->login_character_name = base_cmd->login_character_name.decode(c->language());
  set_console_client_flags(c, base_cmd->sub_version);

  try {
    switch (c->version()) {
      case Version::DC_V2: {
        uint32_t serial_number = stoul(c->serial_number, nullptr, 16);
        c->set_login(c->s->account_index->from_dc_credentials(
            serial_number, c->access_key, c->login_character_name, c->s->data->allow_unregistered_users));
        break;
      }
      case Version::PC_NTE:
      case Version::PC_V2:
        if ((c->sub_version == 0x29) &&
            c->v1_serial_number.empty() &&
            c->v1_access_key.empty() &&
            c->serial_number.empty() &&
            c->access_key.empty() &&
            c->serial_number2.empty() &&
            c->access_key2.empty()) {
          c->channel->version = Version::PC_NTE;
          c->log.info_f("Changed client version to PC_NTE");
          c->set_login(c->s->account_index->from_pc_nte_credentials(
              base_cmd->guild_card_number, c->s->data->allow_unregistered_users && c->s->data->allow_pc_nte));
        } else {
          uint32_t serial_number = stoul(base_cmd->serial_number.decode(), nullptr, 16);
          c->set_login(c->s->account_index->from_pc_credentials(
              serial_number, c->access_key, c->login_character_name, c->s->data->allow_unregistered_users));
        }
        break;
      case Version::GC_NTE:
      case Version::GC_V3:
      case Version::GC_EP3_NTE:
      case Version::GC_EP3: {
        uint32_t serial_number = stoul(base_cmd->serial_number.decode(), nullptr, 16);
        // GC clients should have sent a DB command first which would have created the account if needed
        c->set_login(c->s->account_index->from_gc_credentials(
            serial_number, c->access_key, nullptr, c->login_character_name, false));
        break;
      }
      default:
        throw std::logic_error("unsupported versioned command");
    }

  } catch (const AccountIndex::no_username& e) {
    c->log.info_f("Login failed (no username)");
    send_command(c, 0x04, 0x03);
  } catch (const AccountIndex::incorrect_access_key& e) {
    c->log.info_f("Login failed (incorrect access key)");
    send_command(c, 0x04, 0x03);
  } catch (const AccountIndex::incorrect_password& e) {
    c->log.info_f("Login failed (incorrect password)");
    send_command(c, 0x04, 0x06);
  } catch (const AccountIndex::missing_account& e) {
    c->log.info_f("Login failed (missing account)");
    send_command(c, 0x04, 0x04);
  } catch (const AccountIndex::account_banned& e) {
    c->log.info_f("Login failed (account banned)");
    send_command(c, 0x04, 0x04);
  }

  if (!c->login) {
    c->channel->disconnect();
  } else {
    // On PCv2, we send a B2 command to get the client's specific_version and check whether it has patch support or
    // not; we'll call on_login_complete once we receive the B3 response
    if (c->version() == Version::PC_V2) {
      try {
        auto code = c->s->data->client_functions->get("ReturnToken", SPECIFIC_VERSION_X86_INDETERMINATE);
        std::unordered_map<std::string, uint32_t> label_writes{{"token", c->login->account->account_id}};
        auto resp = co_await send_function_call(c, code, label_writes, nullptr, 0, 0x00400000, 0x0000E000, 0, true);

        if (!c->login) {
          throw std::logic_error("received PC_V2 version detect response with no login");
        }
        if (resp.return_value == c->login->account->account_id) {
          // Client already has the patch that enables patches
          c->set_flag(Client::Flag::HAS_SEND_FUNCTION_CALL);
          c->set_flag(Client::Flag::SEND_FUNCTION_CALL_ACTUALLY_RUNS_CODE);
          c->set_flag(Client::Flag::SEND_FUNCTION_CALL_NO_CACHE_PATCH);
        }
        if (resp.checksum == 0x3677024C) {
          c->set_specific_version(SPECIFIC_VERSION_PC_V2_DEFAULT);
          c->log.info_f("Version detected as {:08X} from PE header checksum {:08X}", c->specific_version, resp.checksum);
        } else if (resp.checksum == 0x058BF2FF) {
          c->set_specific_version(SPECIFIC_VERSION_PC_V2_FINAL);
          c->log.info_f("Version detected as {:08X} from PE header checksum {:08X}", c->specific_version, resp.checksum);
        } else {
          c->set_specific_version(SPECIFIC_VERSION_PC_V2_INDETERMINATE);
          c->log.info_f("Version cannot be determined from PE header checksum {:08X}", resp.checksum);
        }
      } catch (const std::out_of_range& e) {
        c->log.info_f("Cannot determine PSO PC specific version: {}", e.what());
      }
    }
    co_await on_login_complete(c);
  }
}

static asio::awaitable<void> on_9E_XB(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_Login_XB_9E>(msg.data, sizeof(C_LoginExtended_XB_9E));

  if (cmd.is_extended) {
    const auto& cmd = check_size_t<C_LoginExtended_XB_9E>(msg.data);
    if (cmd.extension.lobby_refs[0].menu_id == MenuID::LOBBY) {
      c->preferred_lobby_id = cmd.extension.lobby_refs[0].item_id;
    }
  }
  c->hardware_id = cmd.hardware_id;
  c->channel->language = cmd.language;
  c->v1_serial_number = cmd.v1_serial_number.decode();
  c->v1_access_key = cmd.v1_access_key.decode();
  c->serial_number = cmd.serial_number.decode();
  c->access_key = cmd.access_key.decode();
  c->serial_number2 = cmd.serial_number2.decode();
  c->access_key2 = cmd.access_key2.decode();
  c->login_character_name = cmd.login_character_name.decode(c->language());
  c->xb_netloc = cmd.xb_netloc;
  c->xb_session_key = cmd.xb_session_key;
  c->xb_user_id = cmd.xb_user_id;
  c->xb_user_flags = cmd.xb_user_flags;
  set_console_client_flags(c, cmd.sub_version);

  // The Xbox client formats xb_user_id as %08X%08X, but it puts the low half first, so we have to swap them
  if (std::rotl(stoull(c->access_key, nullptr, 16), 32) != cmd.xb_user_id) {
    throw std::runtime_error("Incorrect access key string");
  }

  try {
    c->set_login(c->s->account_index->from_xb_credentials(
        c->serial_number, cmd.xb_user_id, cmd.xb_netloc.account_id, c->s->data->allow_unregistered_users));
  } catch (const AccountIndex::no_username& e) {
    c->log.info_f("Login failed (no username)");
    send_command(c, 0x04, 0x03);
  } catch (const AccountIndex::incorrect_access_key& e) {
    c->log.info_f("Login failed (incorrect access key)");
    send_command(c, 0x04, 0x03);
  } catch (const AccountIndex::missing_account& e) {
    c->log.info_f("Login failed (missing account)");
    send_command(c, 0x04, 0x03);
  } catch (const AccountIndex::account_banned& e) {
    c->log.info_f("Login failed (account banned)");
    send_command(c, 0x04, 0x04);
  }

  if (!c->login) {
    c->channel->disconnect();
  } else {
    co_await on_login_complete(c);
  }
}

static asio::awaitable<void> on_93_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& base_cmd = check_size_t<C_LoginBase_BB_93>(msg.data, 0xFFFF);
  c->sub_version = base_cmd.sub_version;
  // c->channel->language set after version check
  c->bb_character_index = base_cmd.character_slot;
  c->bb_bank_character_index = base_cmd.character_slot;
  c->bb_connection_phase = base_cmd.connection_phase;
  c->bb_client_code = base_cmd.client_code;
  c->bb_security_token = base_cmd.security_token;
  c->username = base_cmd.username.decode();
  c->password = base_cmd.password.decode();

  if (msg.data.size() == sizeof(C_LoginWithoutHardwareInfo_BB_93)) {
    c->bb_client_config = check_size_t<C_LoginWithoutHardwareInfo_BB_93>(msg.data).client_config;
  } else {
    const auto& full_cmd = check_size_t<C_LoginWithHardwareInfo_BB_93>(msg.data);
    c->hardware_id = full_cmd.hardware_id;
    c->bb_client_config = full_cmd.client_config;
  }
  c->set_flags_for_version(c->version(), base_cmd.sub_version);

  try {
    c->set_login(c->s->account_index->from_bb_credentials(
        c->username, &c->password, c->s->data->allow_unregistered_users));
  } catch (const AccountIndex::no_username& e) {
    c->log.info_f("Login failed (no username)");
    send_client_init_bb(c, 0x08);
  } catch (const AccountIndex::incorrect_password& e) {
    c->log.info_f("Login failed (incorrect password)");
    send_client_init_bb(c, 0x03);
  } catch (const AccountIndex::missing_account& e) {
    c->log.info_f("Login failed (missing account)");
    send_client_init_bb(c, 0x08);
  } catch (const AccountIndex::account_banned& e) {
    c->log.info_f("Login failed (account banned)");
    send_client_init_bb(c, 0x06);
  }
  if (!c->login) {
    c->channel->disconnect();
    co_return;
  }

  std::string version_string = c->bb_client_config.as_string();
  phosg::strip_trailing_zeroes(version_string);
  // If the version string starts with "Ver.", assume it's Sega and apply the normal version encoding logic. Otherwise,
  // assume it's a community mod, almost all of which are based on TethVer12513, so assume that version.
  if (version_string.starts_with("Ver.")) {
    // Basic algorithm: take all numeric characters from the version string and ignore everything else. Treat that as a
    // decimal integer, then base36-encode it into the low 3 bytes of specific_version.
    uint64_t version = 0;
    for (char ch : version_string) {
      if (isdigit(ch)) {
        version = (version * 10) + (ch - '0');
      }
    }
    uint8_t shift = 0;
    uint32_t specific_version = 0;
    while (version) {
      if (shift > 16) {
        throw std::runtime_error("invalid version string");
      }
      uint8_t ch = (version % 36) + '0';
      version /= 36;
      if (ch > '9') {
        ch += 7;
      }
      specific_version |= (ch << shift);
      shift += 8;
    }
    if (!(specific_version & 0x00FF0000)) {
      specific_version |= 0x00300000;
    }
    if (!(specific_version & 0x0000FF00)) {
      specific_version |= 0x00003000;
    }
    if (!(specific_version & 0x000000FF)) {
      specific_version |= 0x00000030;
    }
    c->set_specific_version(0x35000000 | specific_version);

  } else {
    c->set_specific_version(0x35394E4C); // 59NL

    // Note: Tethealla PSOBB is actually Japanese PSOBB, but with most of the files replaced with English
    // text/graphics/etc. For this reason, it still reports its language as Japanese, so we have to account for that
    // manually here.
    if (version_string.starts_with("TethVer")) {
      c->log.info_f("Client is TethVer subtype; forcing English language");
      c->set_flag(Client::Flag::FORCE_ENGLISH_LANGUAGE_BB);
    }
  }
  c->channel->language = c->check_flag(Client::Flag::FORCE_ENGLISH_LANGUAGE_BB) ? Language::ENGLISH : base_cmd.language;

  if (base_cmd.menu_id == MenuID::LOBBY) {
    c->preferred_lobby_id = base_cmd.preferred_lobby_id;
  }

  if (base_cmd.guild_card_number == 0) {
    // There is a (bug? feature?) in the BB client such that it has to receive a reconnect command during the data
    // server phase, or else it won't know where to connect to during character selection. It's not clear why they
    // didn't just make it use the initial connection address by default...
    send_client_init_bb(c, 0);
    send_reconnect(c, c->s->data->connect_address_for_client(c), c->s->data->name_to_port_config.at("bb-data1").port);
    co_return;

  } else if (c->s->data->proxy_destination_bb.has_value()) {
    // Start a proxy session immediately if there's a destination set. We don't send 00E6 (send_client_init_bb) in this
    // case. This is because the login command is resent to the remote server, and we forward its response back to the
    // client directly.
    const auto& [host, port] = *c->s->data->proxy_destination_bb;
    co_await start_proxy_session(c, host, port, c->bb_connection_phase != 0);
    c->proxy_session->remote_client_config_data = c->bb_client_config;
    co_return;

  } else {
    send_client_init_bb(c, 0);
  }

  if (c->bb_connection_phase >= 0x04) {
    // This means the client is done with the data server phase and is in the game server phase; we should send the
    // ship select menu or a lobby join command.
    co_await on_login_complete(c);

  } else if (c->s->data->hide_download_commands) {
    // The BB data server protocol is fairly well-understood and has some large commands, so we omit data logging for
    // clients on the data server.
    c->log.info_f("Client is in the BB data server phase; disabling command data logging for the rest of this client\'s session");
    c->channel->terminal_recv_color = phosg::TerminalFormat::END;
    c->channel->terminal_send_color = phosg::TerminalFormat::END;
  }
}

static void on_96(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_t<C_CharSaveInfo_DCv2_PC_V3_BB_96>(msg.data);
  c->set_flag(Client::Flag::SHOULD_SEND_ENABLE_SAVE);
}

static void on_B1(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);
  send_server_time(c);
}

static void on_B7_Ep3(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);

  // If the client is not in any lobby, assume they're at the main menu and send the menu song (if any).
  auto l = c->lobby.lock();
  if (!l && (c->s->data->ep3_menu_song >= 0)) {
    send_ep3_change_music(c->channel, c->s->data->ep3_menu_song);
  }
}

static void on_BA_Ep3(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& in_cmd = check_size_t<C_MesetaTransaction_Ep3_BA>(msg.data);
  auto l = c->lobby.lock();
  bool is_lobby = l && !l->is_game();

  uint32_t current_meseta, total_meseta_earned;
  if (c->s->data->ep3_infinite_meseta) {
    current_meseta = 1000000;
    total_meseta_earned = 1000000;
  } else if (is_lobby && c->s->data->ep3_jukebox_is_free) {
    current_meseta = c->login->account->ep3_current_meseta;
    total_meseta_earned = c->login->account->ep3_total_meseta_earned;
  } else {
    if (c->login->account->ep3_current_meseta < in_cmd.value) {
      S_MesetaTransaction_Ep3_BA out_cmd = {
          c->login->account->ep3_current_meseta, c->login->account->ep3_total_meseta_earned, in_cmd.request_token};
      send_command(c, msg.command, 0x04, &out_cmd, sizeof(out_cmd));
      return;
    }
    c->login->account->ep3_current_meseta -= in_cmd.value;
    c->login->account->save();
    current_meseta = c->login->account->ep3_current_meseta;
    total_meseta_earned = c->login->account->ep3_total_meseta_earned;
  }

  S_MesetaTransaction_Ep3_BA out_cmd = {current_meseta, total_meseta_earned, in_cmd.request_token};
  send_command(c, msg.command, 0x03, &out_cmd, sizeof(out_cmd));
}

static bool add_next_game_client(std::shared_ptr<Lobby> l) {
  auto it = l->clients_to_add.begin();
  if (it == l->clients_to_add.end()) {
    return false;
  }
  size_t target_client_id = it->first;
  std::shared_ptr<Client> c = it->second.lock();
  l->clients_to_add.erase(it);

  auto tourn = l->tournament_match ? l->tournament_match->tournament.lock() : nullptr;

  // If the game is a tournament match and the client has disconnected before they could join the match, disband the
  // entire game
  if (!c && l->tournament_match) {
    l->log.info_f("Client in slot {} has disconnected before joining the game; disbanding it", target_client_id);
    send_command(l, 0xED, 0x00);
    return false;
  }

  if (l->clients.at(target_client_id) != nullptr) {
    throw std::logic_error("client id is already in use");
  }

  if (tourn) {
    G_SetStateFlags_Ep3_6xB4x03 state_cmd;
    state_cmd.state.turn_num = 1;
    state_cmd.state.battle_phase = Episode3::BattlePhase::INVALID_00;
    state_cmd.state.current_team_turn1 = 0xFF;
    state_cmd.state.current_team_turn2 = 0xFF;
    state_cmd.state.action_subphase = Episode3::ActionSubphase::ATTACK;
    state_cmd.state.setup_phase = Episode3::SetupPhase::REGISTRATION;
    state_cmd.state.registration_phase = Episode3::RegistrationPhase::AWAITING_NUM_PLAYERS;
    state_cmd.state.team_exp.clear(0);
    state_cmd.state.team_dice_bonus.clear(0);
    state_cmd.state.first_team_turn = 0xFF;
    state_cmd.state.tournament_flag = 0x01;
    state_cmd.state.client_sc_card_types.clear(Episode3::CardType::INVALID_FF);
    if ((c->version() != Version::GC_EP3_NTE) && !(c->s->data->ep3_behavior_flags & Episode3::BehaviorFlag::DISABLE_MASKING)) {
      uint8_t mask_key = (phosg::random_object<uint32_t>() % 0xFF) + 1;
      set_mask_for_ep3_game_command(&state_cmd, sizeof(state_cmd), mask_key);
    }
    send_command_t(c, 0xC9, 0x00, state_cmd);
  }

  c->s->change_client_lobby(c, l, true, target_client_id);
  c->set_flag(Client::Flag::LOADING);
  c->log.info_f("LOADING flag set");
  if (tourn) {
    c->set_flag(Client::Flag::LOADING_TOURNAMENT);
  }
  c->disconnect_hooks.emplace(ADD_NEXT_CLIENT_DISCONNECT_HOOK_NAME, [l]() -> void { add_next_game_client(l); });

  return true;
}

static bool start_ep3_battle_table_game_if_ready(std::shared_ptr<Lobby> l, int16_t table_number) {
  if (table_number < 0) {
    // Negative numbers are supposed to mean the client is not seated at a table, so it's an error for this function to
    // be called with a negative table number
    throw std::runtime_error("negative table number");
  }

  // Figure out which clients are at this table. If any client has declined, we never start a match, but we may start a
  // match even if all clients have not yet accepted (in case of a tournament match).
  Version game_version = Version::UNKNOWN;
  std::unordered_map<size_t, std::shared_ptr<Client>> table_clients;
  bool all_clients_accepted = true;
  for (const auto& c : l->iter_clients()) {
    if (c->card_battle_table_number != table_number) {
      continue;
    }
    // Prevent match from starting unless all players are on the same version
    if (game_version == Version::UNKNOWN) {
      game_version = c->version();
    } else if (game_version != c->version()) {
      return false;
    }
    if (c->card_battle_table_seat_number >= 4) {
      throw std::runtime_error("invalid seat number");
    }
    // Apparently this can actually happen; just prevent them from starting a battle if multiple players are in the
    // same seat
    if (!table_clients.emplace(c->card_battle_table_seat_number, c).second) {
      return false;
    }
    if (c->card_battle_table_seat_state == 3) {
      return false;
    }
    if (c->card_battle_table_seat_state != 2) {
      all_clients_accepted = false;
    }
  }
  if (table_clients.size() > 4) {
    throw std::runtime_error("too many clients at battle table");
  }

  // Figure out if this is a tournament match setup
  std::unordered_set<std::shared_ptr<Episode3::Tournament::Match>> tourn_matches;
  for (const auto& it : table_clients) {
    auto team = it.second->ep3_tournament_team.lock();
    auto tourn = team ? team->tournament.lock() : nullptr;
    auto match = tourn ? tourn->next_match_for_team(team) : nullptr;
    // Note: We intentionally don't check for null here. This is to handle the case where a tournament-registered
    // player steps into a seat at a table where a non-tournament-registered player is already present - we should NOT
    // start any match until the non-tournament-registered player leaves,
    // or they both accept (and we start a non-tournament match).
    tourn_matches.emplace(match);
  }

  // Get the tournament. Invariant: both tourn_match and tourn are null, or neither are null.
  auto tourn_match = (tourn_matches.size() == 1) ? *tourn_matches.begin() : nullptr;
  auto tourn = tourn_match ? tourn_match->tournament.lock() : nullptr;
  if (!tourn || !tourn_match->preceding_a->winner_team || !tourn_match->preceding_b->winner_team) {
    tourn.reset();
    tourn_match.reset();
  }

  // If this is a tournament match setup, check if all required players are present and rearrange their client IDs to
  // match their team positions
  std::unordered_map<size_t, std::shared_ptr<Client>> game_clients;
  if (tourn_match) {
    std::unordered_map<size_t, uint32_t> required_account_ids;
    auto add_team_players = [&](std::shared_ptr<const Episode3::Tournament::Team> team, size_t base_index) -> void {
      size_t z = 0;
      for (const auto& player : team->players) {
        if (z >= 2) {
          throw std::logic_error("more than 2 players on team");
        }
        if (player.is_human()) {
          required_account_ids.emplace(base_index + z, player.account_id);
        }
        z++;
      }
    };
    add_team_players(tourn_match->preceding_a->winner_team, 0);
    add_team_players(tourn_match->preceding_b->winner_team, 2);

    // Only count the players if they're all the same version (GC_EP3 or GC_EP3_NTE)
    Version version = Version::UNKNOWN;
    for (const auto& it : required_account_ids) {
      size_t client_id = it.first;
      uint32_t account_id = it.second;
      for (const auto& [_, table_c] : table_clients) {
        if (table_c->login->account->account_id == account_id) {
          if (version == Version::UNKNOWN) {
            version = table_c->version();
          }
          if (version == table_c->version()) {
            game_clients.emplace(client_id, table_c);
          }
        }
      }
    }

    if (game_clients.size() != required_account_ids.size()) {
      // Not all tournament match participants are present, so we can't start the tournament match. (But they can still
      // use the battle table)
      tourn_match.reset();
      tourn.reset();
    } else {
      // If there is already a game for this match, don't allow a new one to start
      for (auto existing_l : l->s->all_lobbies()) {
        if (existing_l->tournament_match == tourn_match) {
          tourn_match.reset();
          tourn.reset();
        }
      }
    }
  }

  // In the non-tournament case (or if the tournament case was rejected above), only start the game if all players have
  // accepted. If they have, just put them in the clients map in seat order.
  if (!tourn_match) {
    if (!all_clients_accepted) {
      return false;
    }
    game_clients = std::move(table_clients);
  }

  // If there are no clients, do nothing (happens when the last player leaves a battle table without starting a game)
  if (game_clients.empty()) {
    return false;
  }

  // At this point, we've checked all the necessary conditions for a game to begin, but create_game_generic can still
  // return null if an internal precondition fails (though this should never happen for Episode 3 games).

  auto c = game_clients.begin()->second;
  auto game = create_game_generic(c, tourn ? tourn->get_name() : "<BattleTable>", "", Episode::EP3);
  if (!game) {
    return false;
  }
  game->tournament_match = tourn_match;
  game->ep3_ex_result_values = (tourn_match && tourn && tourn->get_final_match() == tourn_match)
      ? c->s->data->ep3_tournament_final_round_ex_values
      : c->s->data->ep3_tournament_ex_values;
  game->clients_to_add.clear();
  for (const auto& it : game_clients) {
    game->clients_to_add.emplace(it.first, it.second);
  }

  // Remove all players from the battle table (but don't tell them about this)
  for (const auto& it : game_clients) {
    auto other_c = it.second;
    other_c->card_battle_table_number = -1;
    other_c->card_battle_table_seat_number = 0;
    other_c->disconnect_hooks.erase(BATTLE_TABLE_DISCONNECT_HOOK_NAME);
  }

  // If there's only one client in the match, skip the wait phase - they'll be added to the match immediately by
  // add_next_game_client anyway
  if (game_clients.empty()) {
    throw std::logic_error("no clients to add to battle table match");

  } else if (game_clients.size() != 1) {
    for (const auto& it : game_clients) {
      auto other_c = it.second;
      send_self_leave_notification(other_c);
      std::string message;
      if (tourn) {
        message = std::format(
            "$C7Waiting to begin match in tournament\n$C6{}$C7...\n\n(Hold B+X+START to abort)", tourn->get_name());
      } else {
        message = "$C7Waiting to begin battle table match...\n\n(Hold B+X+START to abort)";
      }
      send_message_box(other_c, message);
    }
  }

  // Add the first client to the game (the remaining clients will be added when the previous is done loading)
  add_next_game_client(game);

  return true;
}

static void on_ep3_battle_table_state_updated(std::shared_ptr<Lobby> l, int16_t table_number) {
  send_ep3_card_battle_table_state(l, table_number);
  start_ep3_battle_table_game_if_ready(l, table_number);
}

static void on_E4_Ep3(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_CardBattleTableState_Ep3_E4>(msg.data);

  // This command can be received shortly after a proxy session closes if the player uses $exit while standing on a
  // battle table pad. In that situation, the player will not be in any lobby, so we just ignore the command.
  auto l = c->lobby.lock();
  if (!l) {
    return;
  }

  if (cmd.seat_number >= 4) {
    throw std::runtime_error("invalid seat number");
  }

  if (msg.flag) {
    if (l->is_game() || !l->is_ep3()) {
      throw std::runtime_error("battle table join command sent in non-CARD lobby");
    }
    c->card_battle_table_number = cmd.table_number;
    c->card_battle_table_seat_number = cmd.seat_number;
    c->card_battle_table_seat_state = 1;

  } else { // Leaving battle table
    c->card_battle_table_number = -1;
    c->card_battle_table_seat_number = 0;
    c->card_battle_table_seat_state = 0;
  }

  on_ep3_battle_table_state_updated(l, cmd.table_number);

  bool should_have_disconnect_hook = (c->card_battle_table_number != -1);

  if (should_have_disconnect_hook && !c->disconnect_hooks.count(BATTLE_TABLE_DISCONNECT_HOOK_NAME)) {
    c->disconnect_hooks.emplace(BATTLE_TABLE_DISCONNECT_HOOK_NAME, [l, c]() -> void {
      int16_t table_number = c->card_battle_table_number;
      c->card_battle_table_number = -1;
      c->card_battle_table_seat_number = 0;
      c->card_battle_table_seat_state = 0;
      if (table_number != -1) {
        on_ep3_battle_table_state_updated(l, table_number);
      }
    });
  } else if (!should_have_disconnect_hook) {
    c->disconnect_hooks.erase(BATTLE_TABLE_DISCONNECT_HOOK_NAME);
  }
}

static void on_E5_Ep3(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_t<S_CardBattleTableConfirmation_Ep3_E5>(msg.data);
  auto l = c->require_lobby();
  if (l->is_game() || !l->is_ep3()) {
    throw std::runtime_error("battle table command sent in non-CARD lobby");
  }

  if (c->card_battle_table_number < 0) {
    throw std::runtime_error("invalid table number");
  }

  if (msg.flag) {
    c->card_battle_table_seat_state = 2;
  } else {
    c->card_battle_table_seat_state = 3;
  }
  on_ep3_battle_table_state_updated(l, c->card_battle_table_number);
}

static void on_DC_Ep3(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);

  auto l = c->lobby.lock();
  if (!l) {
    return;
  }

  if (msg.flag != 0) {
    c->clear_flag(Client::Flag::LOADING_TOURNAMENT);
    l->set_flag(Lobby::Flag::BATTLE_IN_PROGRESS);
    send_command(c, 0xDC, 0x00);
    send_ep3_start_tournament_deck_select_if_all_clients_ready(l);
  } else {
    l->clear_flag(Lobby::Flag::BATTLE_IN_PROGRESS);
  }
}

static void on_tournament_bracket_updated(ServerState* s, std::shared_ptr<const Episode3::Tournament> tourn) {
  tourn->send_all_state_updates();
  if (tourn->get_state() == Episode3::Tournament::State::COMPLETE) {
    auto team = tourn->get_winner_team();
    if (!team->has_any_human_players()) {
      send_ep3_text_message_fmt(s, "$C7A CPU team won\nthe tournament\n$C6{}", tourn->get_name());
    } else {
      send_ep3_text_message_fmt(s, "$C6{}$C7\nwon the tournament\n$C6{}", team->name, tourn->get_name());
    }
    s->ep3_tournament_index->delete_tournament(tourn->get_name());
  } else {
    s->ep3_tournament_index->save();
  }
}

static void on_CA_Ep3(std::shared_ptr<Client> c, Channel::Message& msg) {
  auto l = c->lobby.lock();
  if (!l) {
    // In rare cases (e.g. when two players end a tournament's match results screens at exactly the same time), the
    // client can send a server data command when it's not in any lobby at all. We just ignore such commands.
    return;
  }
  if (!l->is_game() || !l->is_ep3()) {
    throw std::runtime_error("Episode 3 server data request sent outside of Episode 3 game");
  }

  if (l->battle_player) {
    return;
  }

  const auto& header = check_size_t<G_CardServerDataCommandHeader>(msg.data, 0xFFFF);
  if (header.subcommand != 0xB3) {
    throw std::runtime_error("unknown Episode 3 server data request");
  }

  if (!l->ep3_server || l->ep3_server->battle_finished) {

    if (l->s->data->ep3_behavior_flags & Episode3::BehaviorFlag::ENABLE_RECORDING) {
      l->battle_record = std::make_shared<Episode3::BattleRecord>(l->s->data->ep3_behavior_flags);
      for (const auto& existing_c : l->iter_clients()) {
        auto existing_p = existing_c->character_file();
        PlayerLobbyDataDCGC lobby_data;
        lobby_data.name.encode(existing_p->disp.visual.name.decode(existing_c->language()), c->language());
        lobby_data.player_tag = 0x00010000;
        lobby_data.guild_card_number = existing_c->login->account->account_id;
        l->battle_record->add_player(
            lobby_data,
            existing_p->inventory,
            existing_p->disp.to_v123<false>(c->language(), c->language()),
            c->ep3_config ? (c->ep3_config->online_clv_exp / 100) : 0);
      }
    }
    l->create_ep3_server();
  }

  bool battle_finished_before = l->ep3_server->battle_finished;

  try {
    l->ep3_server->on_server_data_input(c, msg.data);
  } catch (const std::exception& e) {
    c->log.error_f("Episode 3 engine returned an error: {}", e.what());
    if (l->battle_record) {
      std::string filename = std::format("system/ep3/battle-records/exc.{}.mzrd", phosg::now());
      phosg::save_file(filename, l->battle_record->serialize());
      c->log.error_f("Saved partial battle record as {}", filename);
    }
    throw;
  }

  // If the battle has finished, finalize the recording and link it to all participating players and spectators
  if (!battle_finished_before && l->ep3_server->battle_finished && l->battle_record) {
    l->battle_record->set_battle_end_timestamp();
    std::unordered_set<std::shared_ptr<Lobby>> lobbies;
    lobbies.emplace(l);
    for (const auto& wl : l->watcher_lobbies) {
      lobbies.emplace(wl);
    }
    for (const auto& rl : lobbies) {
      for (const auto& rc : rl->iter_clients()) {
        rc->ep3_prev_battle_record = l->battle_record;
        if ((rl->s->data->ep3_behavior_flags & Episode3::BehaviorFlag::ENABLE_STATUS_MESSAGES)) {
          send_text_message(rc, "$C7Recording complete");
        }
      }
    }
    l->battle_record.reset();
  }

  if (l->tournament_match &&
      l->ep3_server->setup_phase == Episode3::SetupPhase::BATTLE_ENDED &&
      !l->ep3_server->tournament_match_result_sent) {
    int8_t winner_team_id = l->ep3_server->get_winner_team_id();
    if (winner_team_id == -1) {
      throw std::runtime_error("match complete, but winner team not specified");
    }

    auto tourn = l->tournament_match->tournament.lock();

    std::shared_ptr<Episode3::Tournament::Team> winner_team;
    std::shared_ptr<Episode3::Tournament::Team> loser_team;
    if (winner_team_id == 0) {
      winner_team = l->tournament_match->preceding_a->winner_team;
      loser_team = l->tournament_match->preceding_b->winner_team;
    } else if (winner_team_id == 1) {
      winner_team = l->tournament_match->preceding_b->winner_team;
      loser_team = l->tournament_match->preceding_a->winner_team;
    } else {
      throw std::logic_error("invalid winner team id");
    }
    l->tournament_match->set_winner_team(winner_team);

    uint32_t meseta_reward = 0;
    auto& round_rewards = loser_team->has_any_human_players()
        ? l->s->data->ep3_defeat_player_meseta_rewards
        : l->s->data->ep3_defeat_com_meseta_rewards;
    meseta_reward = (l->tournament_match->round_num - 1 < round_rewards.size())
        ? round_rewards[l->tournament_match->round_num - 1]
        : round_rewards.back();
    if (tourn && (l->tournament_match == tourn->get_final_match())) {
      meseta_reward += l->s->data->ep3_final_round_meseta_bonus;
    }
    for (const auto& player : winner_team->players) {
      if (player.is_human()) {
        auto winner_c = player.client.lock();
        if (winner_c) {
          winner_c->login->account->ep3_current_meseta += meseta_reward;
          winner_c->login->account->ep3_total_meseta_earned += meseta_reward;
          winner_c->login->account->save();
          send_ep3_rank_update(winner_c);
        }
      }
    }
    send_ep3_tournament_match_result(l, meseta_reward);

    if (tourn) {
      on_tournament_bracket_updated(l->s, tourn);
    }
    l->ep3_server->tournament_match_result_sent = true;
  }
}

static void on_E2_Ep3(std::shared_ptr<Client> c, Channel::Message& msg) {
  switch (msg.flag) {
    case 0x00: // Request tournament list
      send_ep3_tournament_list(c, false);
      break;
    case 0x01: { // Check tournament
      auto team = c->ep3_tournament_team.lock();
      if (team) {
        auto tourn = team->tournament.lock();
        if (tourn) {
          send_ep3_tournament_entry_list(c, tourn, false);
        } else {
          send_lobby_message_box(c, "$C7The tournament\nhas concluded.");
        }
      } else {
        send_lobby_message_box(c, "$C7You are not\nregistered in a\ntournament.");
      }
      break;
    }
    case 0x02: { // Cancel tournament entry
      auto team = c->ep3_tournament_team.lock();
      if (team) {
        auto tourn = team->tournament.lock();
        if (tourn) {
          if (tourn->get_state() != Episode3::Tournament::State::COMPLETE) {

            team->unregister_player(c->login->account->account_id);
            on_tournament_bracket_updated(c->s, tourn);
          }
          c->ep3_tournament_team.reset();
        }
      }
      if (c->version() != Version::GC_EP3_NTE) {
        send_ep3_confirm_tournament_entry(c, nullptr);
      }
      break;
    }
    case 0x03: // Create tournament spectator team (get battle list)
    case 0x04: // Join tournament spectator team (get team list)
      send_lobby_message_box(c, "$C7Use View Regular\nBattle for this");
      break;
    default:
      throw std::runtime_error("invalid tournament operation");
  }
}

static void on_D6_V3(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);
  if (c->check_flag(Client::Flag::IN_INFORMATION_MENU)) {
    send_menu(c, c->s->data->information_menu(c->version()));
  } else if (c->check_flag(Client::Flag::AT_WELCOME_MESSAGE)) {
    c->clear_flag(Client::Flag::AT_WELCOME_MESSAGE);
    send_main_menu(c);
  }
}

static void on_09(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_MenuItemInfoRequest_09>(msg.data);

  switch (cmd.menu_id) {
    case MenuID::QUEST_CATEGORIES_EP1_EP3_EP4:
    case MenuID::QUEST_CATEGORIES_EP2:
      // Don't send anything here. The quest filter menu already has short descriptions included with the entries,
      // which the client shows in the usual location on the screen.
      break;
    case MenuID::QUEST_EP1:
    case MenuID::QUEST_EP2: {
      bool is_download_quest = !c->lobby.lock();
      if (!c->s->data->quest_index) {
        send_quest_info(c, "$C7Quests are not available.", 0x00, is_download_quest);
      } else {
        auto q = c->s->data->quest_index->get(cmd.item_id);
        if (!q) {
          send_quest_info(c, "$C4Quest does not\nexist.", 0x00, is_download_quest);
        } else {
          auto var = q->find_variant(c->version(), c->language());
          if (!var) {
            send_quest_info(c, "$C4Quest does not\nexist for this game\nversion.", 0x00, is_download_quest);
          } else {
            send_quest_info(c, var->vmeta.long_description, q->gmeta.description_flag, is_download_quest);
          }
        }
      }
      break;
    }
    case MenuID::QUEST_EP3: {
      auto vis_flag = (c->version() == Version::GC_EP3_NTE)
          ? Episode3::MapIndex::VisibilityFlag::ONLINE_TRIAL
          : Episode3::MapIndex::VisibilityFlag::ONLINE_FINAL;

      auto map = c->s->data->ep3_map_index->map_for_id(cmd.item_id);
      if (!map || !map->check_visibility_flag(vis_flag)) {
        send_quest_info(c, "$C4Map does not exist.", 0x00, true);
      } else {
        auto vm = map->version(c->language());
        send_quest_info(c, vm->map->description.decode(vm->language), 0x00, true);
      }
      break;
    }

    case MenuID::GAME: {
      auto game = c->s->find_lobby(cmd.item_id);
      if (!game) {
        send_ship_info(c, "$C4Game no longer\nexists.");
        break;
      }

      if (!game->is_game()) {
        send_ship_info(c, "$C4Incorrect game ID");

      } else if (is_ep3(c->version()) && game->is_ep3()) {
        send_ep3_game_details(c, game);

      } else {
        std::string info;
        if (c->last_game_info_requested != game->lobby_id) {
          // Send page 1 (players)
          c->last_game_info_requested = game->lobby_id;
          for (size_t x = 0; x < game->max_clients; x++) {
            const auto& game_c = game->clients[x];
            if (game_c.get()) {
              static_assert(NUM_VERSIONS == 14, "Don\'t forget to update the game player listing version tokens");
              static const std::array<const char*, NUM_VERSIONS> version_tokens{
                  " $C4P2$C7", " $C4P4$C7", " $C5DCN$C7", " $C5DCP$C7", " $C2DC1$C7", " $C2DC2$C7", " $C5PCN$C7",
                  " $C2PC$C7", " $C5GCN$C7", " $C2GC$C7", " $C5Ep3N$C7", " $C2Ep3$C7", " $C2XB$C7", " $C2BB$C7"};
              const char* version_token = (game_c->version() != c->version())
                  ? version_tokens.at(static_cast<size_t>(game_c->version()))
                  : "";
              auto player = game_c->character_file();
              std::string name = escape_player_name(player->disp.visual.name.decode(game_c->language()));
              info += std::format("{}{}\n  {} Lv{} {}\n",
                  name,
                  version_token,
                  name_for_char_class(player->disp.visual.sh.char_class),
                  player->disp.stats.level + 1,
                  char_for_language(game_c->language()));
            }
          }
        }

        // If page 1 is blank (there are no players) or we sent page 1 last time, send page 2 (extended info)
        if (info.empty()) {
          c->last_game_info_requested = 0;

          // Suppress the time field during replays, since it will not contain the same value as when the test was
          // recorded
          if (!c->s->immutable) {
            uint64_t seconds_ago = (phosg::now() - game->creation_time) / 1000000ULL;
            uint64_t minutes_ago = seconds_ago / 60;
            uint64_t hours_ago = minutes_ago / 60;
            uint64_t days_ago = hours_ago / 24;
            if (seconds_ago < 1) {
              info = "Time: <1s\n";
            } else if (seconds_ago < 60) {
              info = std::format("Time: {}s\n", seconds_ago);
            } else if (minutes_ago < 60) {
              info = std::format("Time: {}m{}s\n", minutes_ago, seconds_ago % 60);
            } else if (hours_ago < 24) {
              info = std::format("Time: {}h{}m{}s\n", hours_ago, minutes_ago % 60, seconds_ago % 60);
            } else {
              info = std::format("Time: {}d{}h{}m{}s\n", days_ago, hours_ago % 24, minutes_ago % 60, seconds_ago % 60);
            }
          }

          uint8_t effective_section_id = game->effective_section_id();
          if (effective_section_id < 10) {
            info += std::format("Section ID: {}\n", name_for_section_id(effective_section_id));
          }
          if (game->max_level != 0xFFFFFFFF) {
            info += std::format("Req. level: {}-{}\n", game->min_level + 1, game->max_level + 1);
          } else if (game->min_level != 0) {
            info += std::format("Req. level: {}+\n", game->min_level + 1);
          }

          if (game->check_flag(Lobby::Flag::CHEATS_ENABLED)) {
            info += "$C6Cheats enabled$C7\n";
          }
          if (game->check_flag(Lobby::Flag::PERSISTENT)) {
            info += "$C6Persistence enabled$C7\n";
          }

          if (game->quest) {
            info += (game->check_flag(Lobby::Flag::JOINABLE_QUEST_IN_PROGRESS)) ? "$C6Quest: " : "$C4Quest: ";
            if (const auto* var = game->quest->find_variant(Version::UNKNOWN, c->language(), false); var) {
              info += remove_color(var->vmeta.name);
            } else if (const auto* var = game->quest->find_variant(Version::UNKNOWN, Language::UNKNOWN); var) {
              info += remove_color(var->vmeta.name);
            } else {
              info += std::format("$C5<{}>", game->quest->gmeta.quest_number);
            }
            info += "\n";
          } else if (game->check_flag(Lobby::Flag::JOINABLE_QUEST_IN_PROGRESS)) {
            info += "$C6Quest in progress\n";
          } else if (game->check_flag(Lobby::Flag::QUEST_IN_PROGRESS)) {
            info += "$C4Quest in progress\n";
          } else if (game->check_flag(Lobby::Flag::QUEST_SELECTION_IN_PROGRESS)) {
            info += "$C4Selecting quest\n";
          }

          switch (game->drop_mode) {
            case ServerDropMode::DISABLED:
              info += "$C6Drops disabled$C7\n";
              break;
            case ServerDropMode::CLIENT:
              info += "$C6Client drops$C7\n";
              break;
            case ServerDropMode::SERVER_SHARED:
              info += "$C6Server drops$C7\n";
              break;
            case ServerDropMode::SERVER_PRIVATE:
              info += "$C6Private drops$C7\n";
              break;
            case ServerDropMode::SERVER_DUPLICATE:
              info += "$C6Duplicate drops$C7\n";
              break;
          }
        }
        phosg::strip_trailing_whitespace(info);
        send_ship_info(c, info);
      }
      break;
    }

    case MenuID::TOURNAMENTS_FOR_SPEC:
    case MenuID::TOURNAMENTS: {
      if (!is_ep3(c->version())) {
        send_ship_info(c, "Incorrect menu ID");
        break;
      }
      auto tourn = c->s->ep3_tournament_index->get_tournament(cmd.item_id);
      if (tourn) {
        send_ep3_tournament_details(c, tourn);
      }
      break;
    }

    case MenuID::TOURNAMENT_ENTRIES: {
      if (!is_ep3(c->version())) {
        send_ship_info(c, "Incorrect menu ID");
        break;
      }
      uint16_t tourn_num = cmd.item_id >> 16;
      uint16_t team_index = cmd.item_id & 0xFFFF;
      auto tourn = c->s->ep3_tournament_index->get_tournament(tourn_num);
      if (tourn) {
        auto team = tourn->get_team(team_index);
        if (team) {
          std::string message;
          std::string team_name = escape_player_name(team->name);
          if (team_name.empty()) {
            message = "(No registrant)";
          } else if (team->max_players == 1) {
            message = std::format("$C6{}$C7\n{} {} ({})\nPlayers:",
                team_name,
                team->num_rounds_cleared,
                team->num_rounds_cleared == 1 ? "win" : "wins",
                team->is_active ? "active" : "defeated");
          } else {
            message = std::format("$C6{}$C7\n{} {} ({}){}\nPlayers:",
                team_name,
                team->num_rounds_cleared,
                team->num_rounds_cleared == 1 ? "win" : "wins",
                team->is_active ? "active" : "defeated",
                team->password.empty() ? "" : "\n$C4Locked$C7");
          }
          for (const auto& player : team->players) {
            if (player.is_human()) {
              if (player.player_name.empty()) {
                message += std::format("\n  $C6{:08X}$C7", player.account_id);
              } else {
                message += std::format("\n  $C6{}$C7 ({:08X})",
                    escape_player_name(player.player_name), player.account_id);
              }
            } else {
              message += std::format("\n  $C3{} \"{}\"$C7",
                  escape_player_name(player.com_deck->player_name), escape_player_name(player.com_deck->deck_name));
            }
          }
          send_ship_info(c, message);
        } else {
          send_ship_info(c, "$C7No such team");
        }
      } else {
        send_ship_info(c, "$C7No such tournament");
      }
      break;
    }

    default:
      if (!c->last_menu_sent || c->last_menu_sent->menu_id != cmd.menu_id) {
        send_ship_info(c, "Incorrect menu ID");
      } else {
        for (const auto& item : c->last_menu_sent->items) {
          if (item.item_id == cmd.item_id) {
            if (item.get_description != nullptr) {
              send_ship_info(c, item.get_description());
            } else {
              send_ship_info(c, item.description);
            }
            return;
          }
        }
        send_ship_info(c, "$C4Incorrect menu\nitem ID");
      }
      break;
  }
}

static void on_quest_loaded(std::shared_ptr<Lobby> l) {
  if (!l->quest) {
    throw std::logic_error("on_quest_loaded called without a quest loaded");
  }
  auto leader_c = l->clients.at(l->leader_id);
  if (!leader_c) {
    throw std::logic_error("lobby has no leader");
  }

  // Replace the free-play map with the quest's map
  l->load_maps();

  // Delete all floor items
  for (auto& m : l->floor_item_managers) {
    m.clear();
  }

  for (const auto& lc : l->iter_clients()) {
    if (lc->version() == Version::BB_V4) {
      send_rare_enemy_index_list(lc, l->map_state->bb_rare_enemy_indexes);
    }

    lc->delete_overlay();

    if ((l->quest->gmeta.challenge_template_index >= 0) && !is_v4(leader_c->version())) {
      // If the leader is BB, they will send an 02DF command that will create the overlays later; on other versions, we
      // do it at quest start time (now) instead, hence the version check above.
      if (is_v4(lc->version())) {
        lc->change_bank(lc->bb_character_index);
      }
      lc->create_challenge_overlay(
          lc->version(), l->quest->gmeta.challenge_template_index, lc->s->data->level_table(lc->version()));
      lc->log.info_f("Created challenge overlay");
      l->assign_inventory_and_bank_item_ids(lc, true);

    } else if (l->quest->gmeta.battle_rules) {
      if (is_v4(lc->version())) {
        lc->change_bank(lc->bb_character_index);
      }
      lc->create_battle_overlay(l->quest->gmeta.battle_rules, lc->s->data->level_table(lc->version()));
      lc->log.info_f("Created battle overlay");
    }
  }

  // Report quest load count, but only update shared (server/lobby) stats for the first one to avoid overcounting
  bool should_populate_shared = true;
  for (size_t client_id = 0; client_id < l->max_clients; client_id++) {
    const auto& lc = l->clients[client_id];
    if (lc) {
      lc->s->events.on_load_quest(lc->ev_source(), l->quest->gmeta.quest_number, should_populate_shared);
      should_populate_shared = false;
    }
  }
}

void set_lobby_quest(std::shared_ptr<Lobby> l, std::shared_ptr<const Quest> q, bool substitute_v3_for_ep3) {
  if (!l->is_game()) {
    throw std::logic_error("non-game lobby cannot accept a quest");
  }
  if (l->quest) {
    throw std::runtime_error("lobby already has an assigned quest");
  }

  // Only allow loading battle/challenge quests if the game mode is correct
  if ((q->gmeta.challenge_template_index >= 0) != (l->mode == GameMode::CHALLENGE)) {
    throw std::runtime_error("incorrect game mode");
  }
  if ((q->gmeta.battle_rules != nullptr) != (l->mode == GameMode::BATTLE)) {
    throw std::runtime_error("incorrect game mode");
  }

  if (q->gmeta.joinable) {
    l->set_flag(Lobby::Flag::JOINABLE_QUEST_IN_PROGRESS);
  } else {
    l->set_flag(Lobby::Flag::QUEST_IN_PROGRESS);
  }
  l->clear_flag(Lobby::Flag::QUEST_SELECTION_IN_PROGRESS);
  l->clear_flag(Lobby::Flag::PERSISTENT);

  l->quest = q;
  if (l->episode != Episode::EP3) {
    l->episode = q->gmeta.episode;
  }
  if (l->quest->gmeta.allowed_drop_modes) {
    l->allowed_drop_modes = l->quest->gmeta.allowed_drop_modes;
    l->drop_mode = l->quest->gmeta.default_drop_mode;
  }
  if (l->quest->gmeta.challenge_difficulty != Difficulty::UNKNOWN) {
    l->difficulty = l->quest->gmeta.challenge_difficulty;
  }
  l->create_item_creator();

  size_t num_clients_with_loading_flag = 0;
  for (size_t client_id = 0; client_id < l->max_clients; client_id++) {
    const auto& lc = l->clients[client_id];
    if (!lc) {
      continue;
    }

    Version effective_version = (substitute_v3_for_ep3 && is_ep3(lc->version())) ? Version::GC_V3 : lc->version();

    auto var = q->find_variant(effective_version, lc->language());
    if (!var) {
      send_lobby_message_box(lc, "$C6Quest does not exist\nfor this game version.");
      lc->channel->disconnect();
      break;
    }
    send_quest_variant(lc, q, *var);

    // There is no such thing as command AC (quest barrier) on PSO V1 and V2; quests just start immediately when
    // they're done downloading. (This is also the case on GC Trial Edition.) There are also no chunk acknowledgements
    // (C->S 13 commands) like there are on v3 and later. So, for pre-V3 clients, we can just not set the loading flag,
    // since we won't be told when to clear it later.
    // TODO: For V3 and V4 clients, the quest doesn't finish loading here, so technically we should queue up commands
    // sent by pre-V3 clients, since they might start the quest before V3/V4 clients do. We can probably use a method
    // similar to game_join_command_queue.
    if (!is_v1_or_v2(lc->version())) {
      num_clients_with_loading_flag++;
      lc->set_flag(Client::Flag::LOADING_QUEST);
      lc->log.info_f("LOADING_QUEST flag set");
      lc->disconnect_hooks.emplace(QUEST_BARRIER_DISCONNECT_HOOK_NAME, [l]() -> void {
        send_quest_barrier_if_all_clients_ready(l);
      });
    } else {
      lc->log.info_f("LOADING_QUEST flag skipped");
    }
  }

  if (num_clients_with_loading_flag == 0) {
    l->log.info_f("No clients require the LOADING_QUEST flag; starting quest now");
    on_quest_loaded(l);
  }
}

static asio::awaitable<void> on_10_main_menu(std::shared_ptr<Client> c, uint32_t item_id) {
  switch (item_id) {
    case MainMenuItemID::GO_TO_LOBBY: {
      co_await send_auto_patches_if_needed(c);
      co_await enable_save_if_needed(c);
      send_lobby_list(c);
      if (is_pre_v1(c->version())) {
        co_await send_get_player_info(c);
      }
      if (!c->lobby.lock()) {
        c->s->add_client_to_available_lobby(c, false);
      }
      break;
    }

    case MainMenuItemID::INFORMATION: {
      send_menu(c, c->s->data->information_menu(c->version()));
      c->set_flag(Client::Flag::IN_INFORMATION_MENU);
      break;
    }

    case MainMenuItemID::PROXY_DESTINATIONS:
      send_proxy_destinations_menu(c);
      break;

    case MainMenuItemID::DOWNLOAD_QUESTS: {
      send_quest_categories_menu(c, QuestMenuType::DOWNLOAD, Episode::NONE);
      break;
    }

    case MainMenuItemID::PATCH_SWITCHES: {
      if (!c->check_flag(Client::Flag::HAS_SEND_FUNCTION_CALL)) {
        throw std::runtime_error("client does not support send_function_call");
      }
      // We have to prepare the client for patches here, even though we don't send them from this mennu, because we
      // need to know the client's specific_version before sending the menu.
      co_await prepare_client_for_patches(c);
      send_menu(c, c->s->data->client_functions->patch_switches_menu(c->specific_version, c->s->data->auto_patches, c->login->account->auto_patches_enabled));
      break;
    }

    case MainMenuItemID::PROGRAMS: {
      if (!c->check_flag(Client::Flag::HAS_SEND_FUNCTION_CALL)) {
        throw std::runtime_error("client does not support send_function_call");
      }
      co_await prepare_client_for_patches(c);
      send_menu(c, c->s->data->dol_file_index->menu);
      break;
    }

    case MainMenuItemID::DISCONNECT:
      if (c->version() == Version::XB_V3) {
        // On XB (at least via Insignia) the server has to explicitly tell the client to disconnect using this command.
        send_command(c, 0x05, 0x00);
      }
      c->channel->disconnect();
      break;

    case MainMenuItemID::CLEAR_LICENSE: {
      auto conf_menu = std::make_shared<Menu>(MenuID::CLEAR_LICENSE_CONFIRMATION, c->s->data->name);
      conf_menu->items.emplace_back(ClearLicenseConfirmationMenuItemID::CANCEL, "Go back",
          "Go back to the\nmain menu", 0);
      conf_menu->items.emplace_back(ClearLicenseConfirmationMenuItemID::CLEAR_LICENSE, "Clear license",
          "Disconnect with an\ninvalid license error\nso you can enter a\ndifferent serial\nnumber, access key,\nor password",
          MenuItem::Flag::INVISIBLE_ON_DC_PROTOS | MenuItem::Flag::INVISIBLE_ON_PC_NTE | MenuItem::Flag::INVISIBLE_ON_XB | MenuItem::Flag::INVISIBLE_ON_BB);

      send_menu(c, conf_menu);
      send_ship_info(c, "Are you sure?");
      break;
    }

    default:
      send_message_box(c, "Incorrect menu item ID.");
      break;
  }
}

static void on_10_clear_license_confirmation(std::shared_ptr<Client> c, uint32_t item_id) {
  switch (item_id) {
    case ClearLicenseConfirmationMenuItemID::CANCEL:
      send_main_menu(c);
      break;
    case ClearLicenseConfirmationMenuItemID::CLEAR_LICENSE:
      send_command(c, 0x9A, 0x04);
      c->channel->disconnect();
      break;
    default:
      send_message_box(c, "Incorrect menu option");
      c->channel->disconnect();
  }
}

static void on_10_information(std::shared_ptr<Client> c, uint32_t item_id) {
  if (item_id == InformationMenuItemID::GO_BACK) {
    c->clear_flag(Client::Flag::IN_INFORMATION_MENU);
    send_main_menu(c);
  } else {
    try {
      send_message_box(c, c->s->data->information_contents_for_client(c)->at(item_id));
    } catch (const std::out_of_range&) {
      send_message_box(c, "$C6No such information exists.");
    }
  }
}

static void on_10_proxy_options(std::shared_ptr<Client> c, uint32_t item_id) {
  switch (item_id) {
    case ProxyOptionsMenuItemID::GO_BACK:
      send_proxy_destinations_menu(c);
      return;
    case ProxyOptionsMenuItemID::CHAT_COMMANDS:
      if (c->can_use_chat_commands()) {
        c->toggle_flag(Client::Flag::PROXY_CHAT_COMMANDS_ENABLED);
      } else {
        c->clear_flag(Client::Flag::PROXY_CHAT_COMMANDS_ENABLED);
      }
      break;
    case ProxyOptionsMenuItemID::PLAYER_NOTIFICATIONS:
      c->toggle_flag(Client::Flag::PROXY_PLAYER_NOTIFICATIONS_ENABLED);
      break;
    case ProxyOptionsMenuItemID::DROP_NOTIFICATIONS:
      switch (c->get_drop_notification_mode()) {
        case Client::ItemDropNotificationMode::NOTHING:
          c->set_drop_notification_mode(Client::ItemDropNotificationMode::RARES_ONLY);
          break;
        case Client::ItemDropNotificationMode::RARES_ONLY:
          c->set_drop_notification_mode(Client::ItemDropNotificationMode::ALL_ITEMS);
          break;
        case Client::ItemDropNotificationMode::ALL_ITEMS:
          c->set_drop_notification_mode(Client::ItemDropNotificationMode::ALL_ITEMS_INCLUDING_MESETA);
          break;
        case Client::ItemDropNotificationMode::ALL_ITEMS_INCLUDING_MESETA:
          c->set_drop_notification_mode(Client::ItemDropNotificationMode::NOTHING);
          break;
      }
      break;
    case ProxyOptionsMenuItemID::INFINITE_HP:
      c->toggle_flag(Client::Flag::INFINITE_HP_ENABLED);
      break;
    case ProxyOptionsMenuItemID::INFINITE_TP:
      c->toggle_flag(Client::Flag::INFINITE_TP_ENABLED);
      break;
    case ProxyOptionsMenuItemID::FAST_KILLS:
      c->toggle_flag(Client::Flag::FAST_KILLS_ENABLED);
      break;
    case ProxyOptionsMenuItemID::SWITCH_ASSIST:
      c->toggle_flag(Client::Flag::SWITCH_ASSIST_ENABLED);
      break;
    case ProxyOptionsMenuItemID::EP3_INFINITE_MESETA:
      c->toggle_flag(Client::Flag::PROXY_EP3_INFINITE_MESETA_ENABLED);
      break;
    case ProxyOptionsMenuItemID::EP3_INFINITE_TIME:
      c->toggle_flag(Client::Flag::PROXY_EP3_INFINITE_TIME_ENABLED);
      break;
    case ProxyOptionsMenuItemID::EP3_UNMASK_WHISPERS:
      c->toggle_flag(Client::Flag::PROXY_EP3_UNMASK_WHISPERS);
      break;
    case ProxyOptionsMenuItemID::BLOCK_EVENTS:
      c->override_lobby_event = (c->override_lobby_event == 0xFF) ? 0x00 : 0xFF;
      break;
    case ProxyOptionsMenuItemID::BLOCK_PATCHES:
      c->toggle_flag(Client::Flag::PROXY_BLOCK_FUNCTION_CALLS);
      break;
    case ProxyOptionsMenuItemID::SAVE_FILES:
      c->toggle_flag(Client::Flag::PROXY_SAVE_FILES);
      break;
    default:
      send_message_box(c, "Incorrect menu item ID.");
      return;
  }
  send_menu(c, proxy_options_menu_for_client(c));
}

static asio::awaitable<void> on_10_proxy_destinations(std::shared_ptr<Client> c, uint32_t item_id) {
  if (item_id == ProxyDestinationsMenuItemID::GO_BACK) {
    send_main_menu(c);

  } else if (item_id == ProxyDestinationsMenuItemID::OPTIONS) {
    send_menu(c, proxy_options_menu_for_client(c));

  } else {

    const std::pair<std::string, uint16_t>* dest = nullptr;
    try {
      dest = &c->s->data->proxy_destinations(c->version()).at(item_id);
    } catch (const std::out_of_range&) {
    }

    if (!dest) {
      send_message_box(c, "$C6No such destination exists.");
      c->channel->disconnect();
    } else {
      // Clear Check Tactics menu so client won't see newserv tournament state while logically on another server. There
      // is no such command on Trial Edition though, so only do this on Ep3 final.
      if (c->version() == Version::GC_EP3) {
        send_ep3_confirm_tournament_entry(c, nullptr);
      }

      co_await enable_save_if_needed(c);
      co_await start_proxy_session(c, dest->first, dest->second, false);
    }
  }
}

static void on_10_game_menu(std::shared_ptr<Client> c, uint32_t item_id, const std::string& password) {
  auto game = c->s->find_lobby(item_id);
  if (!game) {
    send_lobby_message_box(c, "$C7You cannot join this\ngame because it no\nlonger exists.");
    return;
  }
  switch (game->join_error_for_client(c, &password)) {
    case Lobby::JoinError::ALLOWED:
      if (!c->s->change_client_lobby(c, game)) {
        throw std::logic_error("client cannot join game after all preconditions satisfied");
      }
      if (game->is_game()) {
        c->set_flag(Client::Flag::LOADING);
        c->log.info_f("LOADING flag set");

        // If no one was in the game before, then there's no leader to send the game state - send it to the joining
        // player (who is now the leader)
        if (game->count_clients() == 1) {
          c->set_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_ITEM_STATE);
          c->set_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_ENEMY_AND_SET_STATE);
          c->set_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_OBJECT_STATE);
          c->set_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_FLAG_STATE);
        }
      }
      break;
    case Lobby::JoinError::FULL:
      send_lobby_message_box(c, "$C7You cannot join this\ngame because it is\nfull.");
      break;
    case Lobby::JoinError::VERSION_CONFLICT:
      send_lobby_message_box(c, "$C7You cannot join this\ngame because it is\nfor a different\nversion of PSO.");
      break;
    case Lobby::JoinError::QUEST_SELECTION_IN_PROGRESS:
      send_lobby_message_box(c, "$C7You cannot join this\ngame because the\nplayers are currently\nchoosing a quest.");
      break;
    case Lobby::JoinError::QUEST_IN_PROGRESS:
      send_lobby_message_box(c, "$C7You cannot join this\ngame because a\nquest is already\nin progress.");
      break;
    case Lobby::JoinError::BATTLE_IN_PROGRESS:
      send_lobby_message_box(c, "$C7You cannot join this\ngame because a\nbattle is already\nin progress.");
      break;
    case Lobby::JoinError::LOADING:
      send_lobby_message_box(c, "$C7You cannot join this\ngame because\nanother player is\ncurrently loading.\nTry again soon.");
      break;
    case Lobby::JoinError::SOLO:
      send_lobby_message_box(c, "$C7You cannot join this\ngame because it is\na Solo Mode game.");
      break;
    case Lobby::JoinError::INCORRECT_PASSWORD:
      send_lobby_message_box(c, "$C7Incorrect password.");
      break;
    case Lobby::JoinError::LEVEL_TOO_LOW: {
      send_lobby_message_box(c, std::format("$C7You must be level\n{} or above to\njoin this game.", static_cast<size_t>(game->min_level + 1)));
      break;
    }
    case Lobby::JoinError::LEVEL_TOO_HIGH: {
      send_lobby_message_box(c, std::format("$C7You must be level\n{} or below to\njoin this game.", static_cast<size_t>(game->max_level + 1)));
      break;
    }
    case Lobby::JoinError::NO_ACCESS_TO_QUEST:
      send_lobby_message_box(c, "$C7You don't have access\nto the quest in progress\nin this game, or there\nis no space for another\nplayer in the quest.");
      break;
    default:
      send_lobby_message_box(c, "$C7You cannot join this\ngame.");
      break;
  }
}

static void on_10_quest_categories(std::shared_ptr<Client> c, uint32_t item_id) {
  if (is_ep3(c->version())) {
    if (!c->s->data->ep3_map_index) {
      send_lobby_message_box(c, "$C7Quests are not available.");
      return;
    }
    send_ep3_download_quest_menu(c, item_id);

  } else {
    if (!c->s->data->quest_index) {
      send_lobby_message_box(c, "$C7Quests are not available.");
      return;
    }

    std::shared_ptr<Lobby> l = c->lobby.lock();
    Episode episode = l ? l->episode : Episode::NONE;
    uint16_t version_flags = (1 << static_cast<size_t>(c->version())) | (l ? l->quest_version_flags() : 0);
    QuestIndex::IncludeCondition include_condition = nullptr;
    if (l && !c->login->account->check_flag(Account::Flag::DISABLE_QUEST_REQUIREMENTS)) {
      include_condition = l->quest_include_condition();
    }

    const auto& quests = c->s->data->quest_index->filter(episode, version_flags, item_id, include_condition);
    send_quest_menu(c, quests, !l);
  }
}

static void on_10_quest_menu(std::shared_ptr<Client> c, uint32_t item_id) {
  if (is_ep3(c->version())) {
    throw std::runtime_error("Episode 1/2/4 quests cannot be downloaded by Ep3 clients");
  }

  if (!c->s->data->quest_index) {
    send_lobby_message_box(c, "$C7Quests are not\navailable.");
    return;
  }
  auto q = c->s->data->quest_index->get(item_id);
  if (!q) {
    send_lobby_message_box(c, "$C7Quest does not exist.");
    return;
  }

  // If the client is not in a lobby, send it as a download quest; otherwise, they must be in a game to load a quest.
  auto l = c->lobby.lock();
  if (l && !l->is_game()) {
    send_lobby_message_box(c, "$C7Quests cannot be\nloaded in lobbies.");
    return;
  }

  if (l) {
    if (q->gmeta.episode == Episode::EP3) {
      send_lobby_message_box(c, "$C7Episode 3 quests\ncannot be loaded\nvia this interface.");
      return;
    }
    if (l->quest) {
      send_lobby_message_box(c, "$C7A quest is already\nin progress.");
      return;
    }
    if (l->quest_include_condition()(q) != QuestIndex::IncludeState::AVAILABLE) {
      send_lobby_message_box(c, "$C7This quest has not\nbeen unlocked for\nall players in this\ngame.");
      return;
    }
    set_lobby_quest(l, q);

  } else {
    const auto* var = q->find_variant(c->version(), c->language());
    if (!var) {
      send_lobby_message_box(c, "$C7Quest does not exist\nfor this game version.");
      return;
    }
    // On BB, Sega apparently removed the pr2 encoding for download quests, but the rest of the flow seems like a relic
    // from the Xbox implementation - if you send a download quest to a BB client, you get a message saying the Xbox
    // doesn't have enough free blocks to save the quest data. We implement the format BB apparently expects anyway.
    Quest::Variant dl_var;
    if (is_v4(c->version())) {
      dl_var = *var;
      dl_var.is_dlq_encoded = true;
    } else {
      dl_var = create_download_quest_variant(*var, c->language());
    }
    send_quest_variant(c, q, dl_var);
  }
}

static void on_10_ep3_download_quest_menu(std::shared_ptr<Client> c, uint32_t item_id) {
  if (!is_ep3(c->version())) {
    throw std::runtime_error("Episode 3 quests can only be downloaded by Ep3 clients");
  }
  if (c->lobby.lock()) {
    throw std::runtime_error("Episode 3 quests can only be downloaded when client is not in a lobby");
  }

  auto map = c->s->data->ep3_map_index->map_for_id(item_id);

  auto vis_flag = (c->version() == Version::GC_EP3_NTE)
      ? Episode3::MapIndex::VisibilityFlag::ONLINE_TRIAL
      : Episode3::MapIndex::VisibilityFlag::ONLINE_FINAL;
  if (!map->check_visibility_flag(vis_flag)) {
    throw std::runtime_error("map is not visible to this client");
  }

  auto vm = map->version(c->language());
  auto name = vm->map->name.decode(vm->language);
  std::string filename = std::format("m{:06}p_{:c}.bin", map->map_number, tolower(char_for_language(vm->language)));
  auto data = (c->version() == Version::GC_EP3_NTE) ? vm->trial_download() : vm->compressed(false);
  send_open_quest_file(c, name, filename, "", map->map_number, QuestFileType::EPISODE_3, data);
}

static void on_10_patch_switches(std::shared_ptr<Client> c, uint32_t item_id) {
  if (item_id == PatchesMenuItemID::GO_BACK) {
    send_main_menu(c);

  } else {
    if (!c->check_flag(Client::Flag::HAS_SEND_FUNCTION_CALL)) {
      throw std::runtime_error("client does not support send_function_call");
    }

    auto fn = c->s->data->client_functions->get_by_menu_item_id(item_id);
    if (!c->login->account->auto_patches_enabled.emplace(fn->short_name).second) {
      c->login->account->auto_patches_enabled.erase(fn->short_name);
    }
    c->login->account->save();
    send_menu(c, c->s->data->client_functions->patch_switches_menu(c->specific_version, c->s->data->auto_patches, c->login->account->auto_patches_enabled));
  }
}

static asio::awaitable<void> on_10_programs(std::shared_ptr<Client> c, uint32_t item_id) {
  if (item_id == ProgramsMenuItemID::GO_BACK) {
    send_main_menu(c);
  } else {
    if (!c->check_flag(Client::Flag::HAS_SEND_FUNCTION_CALL)) {
      throw std::runtime_error("client does not support send_function_call");
    }
    co_await send_dol_file(c, c->s->data->dol_file_index->item_id_to_file.at(item_id)); // Disconnects the client
  }
}

static void on_10_tournaments(std::shared_ptr<Client> c, uint32_t menu_id, uint32_t item_id) {
  if (!is_ep3(c->version())) {
    throw std::runtime_error("non-Episode 3 client attempted to join tournament");
  }
  auto tourn = c->s->ep3_tournament_index->get_tournament(item_id);
  if (tourn) {
    send_ep3_tournament_entry_list(c, tourn, (menu_id == MenuID::TOURNAMENTS_FOR_SPEC));
  }
}

static void on_10_tournament_entries(
    std::shared_ptr<Client> c, uint32_t item_id, std::string&& team_name, std::string&& password) {
  if (!is_ep3(c->version())) {
    throw std::runtime_error("non-Episode 3 client attempted to join tournament");
  }
  if (c->ep3_tournament_team.lock()) {
    send_lobby_message_box(c, "$C7You are registered\nin a different\ntournament already");
    return;
  }
  if (team_name.empty()) {
    team_name = c->character_file()->disp.visual.name.decode(c->language());
    team_name += std::format("/{:X}", c->login->account->account_id);
  }
  uint16_t tourn_num = item_id >> 16;
  uint16_t team_index = item_id & 0xFFFF;
  auto tourn = c->s->ep3_tournament_index->get_tournament(tourn_num);
  if (tourn) {
    auto team = tourn->get_team(team_index);
    if (team) {
      try {
        team->register_player(c, team_name, password);
        c->ep3_tournament_team = team;
        tourn->send_all_state_updates();
        std::string message = std::format("$C7You are registered in $C6{}$C7.\n\
\n\
After the tournament begins, start your matches\n\
by standing at any Battle Table along with your\n\
partner (if any) and opponent(s).",
            tourn->get_name());
        send_ep3_timed_message_box(c->channel, 240, message);

        c->s->ep3_tournament_index->save();

      } catch (const std::exception& e) {
        send_lobby_message_box(c, std::format("Cannot join team:\n{}", e.what()));
      }
    } else {
      send_lobby_message_box(c, "Team does not exist");
    }
  } else {
    send_lobby_message_box(c, "Tournament does\nnot exist");
  }
}

template <bool UsesUTF16>
static asio::awaitable<void> on_10(std::shared_ptr<Client> c, Channel::Message& msg) {
  constexpr TextEncoding Encoding = UsesUTF16 ? TextEncoding::UTF16 : TextEncoding::MARKED;

  const auto& base_cmd = check_size_t<C_MenuSelectionBase_10>(msg.data, 0xFFFF);

  std::string name;
  std::string password;
  switch (msg.data.size()) {
    case sizeof(C_MenuSelectionBase_10):
      break;
    case sizeof(C_MenuSelectionWithNameT_10<Encoding>): {
      static_assert(
          sizeof(C_MenuSelectionWithNameT_10<Encoding>) == sizeof(C_MenuSelectionWithPasswordT_10<Encoding>),
          "Single-flag 10 commands should be the same size");
      if (msg.flag & 1) {
        const auto& cmd = check_size_t<C_MenuSelectionWithNameT_10<Encoding>>(msg.data);
        name = cmd.name.decode(c->language());
      } else if (msg.flag & 2) {
        const auto& cmd = check_size_t<C_MenuSelectionWithPasswordT_10<Encoding>>(msg.data);
        password = cmd.password.decode(c->language());
      }
      break;
    }
    case sizeof(C_MenuSelectionWithNameAndPasswordT_10<Encoding>): {
      const auto& cmd = check_size_t<C_MenuSelectionWithNameAndPasswordT_10<Encoding>>(msg.data);
      name = cmd.name.decode(c->language());
      password = cmd.password.decode(c->language());
      break;
    }
    default:
      throw std::runtime_error("unknown menu selection format");
  }

  switch (base_cmd.menu_id) {
    case MenuID::MAIN:
      co_await on_10_main_menu(c, base_cmd.item_id);
      break;
    case MenuID::CLEAR_LICENSE_CONFIRMATION:
      on_10_clear_license_confirmation(c, base_cmd.item_id);
      break;
    case MenuID::INFORMATION:
      on_10_information(c, base_cmd.item_id);
      break;
    case MenuID::PROXY_OPTIONS:
      on_10_proxy_options(c, base_cmd.item_id);
      break;
    case MenuID::PROXY_DESTINATIONS:
      co_await on_10_proxy_destinations(c, base_cmd.item_id);
      break;
    case MenuID::GAME:
      on_10_game_menu(c, base_cmd.item_id, std::move(password));
      break;
    case MenuID::QUEST_CATEGORIES_EP1_EP3_EP4:
    case MenuID::QUEST_CATEGORIES_EP2:
      on_10_quest_categories(c, base_cmd.item_id);
      break;
    case MenuID::QUEST_EP1:
    case MenuID::QUEST_EP2:
      on_10_quest_menu(c, base_cmd.item_id);
      break;
    case MenuID::QUEST_EP3:
      on_10_ep3_download_quest_menu(c, base_cmd.item_id);
      break;
    case MenuID::PATCH_SWITCHES:
      on_10_patch_switches(c, base_cmd.item_id);
      break;
    case MenuID::PROGRAMS:
      co_await on_10_programs(c, base_cmd.item_id);
      break;
    case MenuID::TOURNAMENTS_FOR_SPEC:
    case MenuID::TOURNAMENTS:
      on_10_tournaments(c, base_cmd.menu_id, base_cmd.item_id);
      break;
    case MenuID::TOURNAMENT_ENTRIES:
      on_10_tournament_entries(c, base_cmd.item_id, std::move(name), std::move(password));
      break;
    default:
      send_message_box(c, "Incorrect menu ID");
      break;
  }
}

static asio::awaitable<void> on_84(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_LobbySelection_84>(msg.data);

  if (c->check_flag(Client::Flag::AWAITING_ENABLE_B2_QUEST)) {
    co_await start_login_server_procedure(c);
    c->clear_flag(Client::Flag::AWAITING_ENABLE_B2_QUEST);
    co_return;
  }

  if (cmd.menu_id != MenuID::LOBBY) {
    send_message_box(c, "Incorrect menu ID");
    co_return;
  }

  if (!c->lobby.lock()) {
    // If the client isn't in any lobby, then they just left a game. Add them to the lobby they requested, but fall
    // back to another lobby if it's full.
    c->preferred_lobby_id = cmd.item_id;
    c->s->add_client_to_available_lobby(c, false);

  } else {
    // If the client already is in a lobby, then they're using the lobby teleporter; add them to the lobby they
    // requested or send a failure message.
    auto new_lobby = c->s->find_lobby(cmd.item_id);
    if (!new_lobby) {
      send_lobby_message_box(c, "$C6Can't change lobby\n\n$C7The lobby does not\nexist.");
      co_return;
    }
    if (new_lobby->is_game()) {
      send_lobby_message_box(c, "$C6Can't change lobby\n\n$C7The specified lobby\nis a game.");
      co_return;
    }
    if (new_lobby->is_ep3() && !is_ep3(c->version())) {
      send_lobby_message_box(c, "$C6Can't change lobby\n\n$C7The lobby is for\nEpisode 3 only.");
      co_return;
    }
    if (!c->s->change_client_lobby(c, new_lobby)) {
      send_lobby_message_box(c, "$C6Can\'t change lobby\n\n$C7The lobby is full.");
    }
  }
}

static void on_08_E6(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);
  send_game_menu(c, (msg.command == 0xE6), false);
}

static void on_1F(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);
  send_menu(c, c->s->data->information_menu(c->version()), true);
}

static asio::awaitable<void> on_A0_A1(std::shared_ptr<Client> c, Channel::Message&) {
  // The client sends data in this command, but none of it is important. We intentionally don't call check_size here,
  // but just ignore the data.

  // Delete the player from the lobby they're in (but only visible to themself). This makes it safe to allow the player
  // to choose download quests from the main menu again - if we didn't do this, they could move in the lobby after
  // canceling the download quests menu, which looks really bad.
  send_self_leave_notification(c);

  // Sending a blank message box here works around the bug where the log window contents appear prepended to the next
  // large message box. But, we don't have to do this if we're not going to show the welcome message or information
  // menu (that is, if the client will not send a close confirmation).
  if (!c->check_flag(Client::Flag::NO_D6)) {
    send_message_box(c, "");
  }

  return start_login_server_procedure(c);
}

static asio::awaitable<void> on_8E_DCNTE(std::shared_ptr<Client> c, Channel::Message& msg) {
  if (c->version() == Version::DC_NTE) {
    return on_A0_A1(c, msg);
  } else {
    throw std::runtime_error("non-DCNTE client sent 8E");
  }
}

static asio::awaitable<void> on_8F_DCNTE(std::shared_ptr<Client> c, Channel::Message& msg) {
  if (c->version() == Version::DC_NTE) {
    return on_A0_A1(c, msg);
  } else {
    throw std::runtime_error("non-DCNTE client sent 8F");
  }
}

static void on_B3(std::shared_ptr<Client> c, Channel::Message& msg) {
  auto& cmd = check_size_t<C_ExecuteCodeResult_B3>(msg.data);
  if (!c->function_call_response_queue.empty()) {
    auto& prom = c->function_call_response_queue.front();
    if (prom) {
      prom->set_value(std::move(cmd));
    }
    c->function_call_response_queue.pop_front();
  } else {
    c->log.warning_f("Received function call response but response queue is empty");
  }
}

static void on_A2(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);

  auto l = c->lobby.lock();
  if (!l || !l->is_game()) {
    send_lobby_message_box(c, "$C7Quests are not available\nin lobbies.");

  } else if (is_ep3(c->version())) {
    send_lobby_message_box(c, "$C7Episode 3 does not\nprovide online quests\nvia this interface.");

  } else {
    QuestMenuType menu_type;
    if ((c->version() == Version::BB_V4) && msg.flag) {
      menu_type = QuestMenuType::GOVERNMENT;
    } else {
      switch (l->mode) {
        case GameMode::NORMAL:
          menu_type = QuestMenuType::NORMAL;
          break;
        case GameMode::BATTLE:
          menu_type = QuestMenuType::BATTLE;
          break;
        case GameMode::CHALLENGE:
          menu_type = QuestMenuType::CHALLENGE;
          break;
        case GameMode::SOLO:
          menu_type = QuestMenuType::SOLO;
          break;
        default:
          throw std::logic_error("invalid game mode");
      }
    }

    send_quest_categories_menu(c, menu_type, l->episode);
    l->set_flag(Lobby::Flag::QUEST_SELECTION_IN_PROGRESS);
  }
}

static void on_A9(std::shared_ptr<Client> c, Channel::Message&) {
  auto l = c->require_lobby();
  if (l->is_game() && (c->lobby_client_id == l->leader_id)) {
    l->clear_flag(Lobby::Flag::QUEST_SELECTION_IN_PROGRESS);
  }
}

static void on_joinable_quest_loaded(std::shared_ptr<Client> c) {
  auto l = c->require_lobby();
  if (!l->is_game() || !l->quest) {
    throw std::runtime_error("joinable quest load completed in non-game");
  }
  auto leader_c = l->clients.at(l->leader_id);
  if (!leader_c) {
    throw std::logic_error("lobby leader is missing");
  }

  // On BB, ask the leader to send the quest state to the joining player (and we'll need to use the game join command
  // queue to avoid any item ID races). On other versions, the server will have to generate the state commands; this
  // happens when the response to the ping (1D) is received, so we don't need the game join command queue in that case.
  if (leader_c->version() == Version::BB_V4) {
    send_command(leader_c, 0xDD, c->lobby_client_id);
    l->log.info_f("Expecting {} to send 6x6B, 6x6C, 6x6D, and 6x6E to {}, and 6x72 to all",
        leader_c->channel->name, c->channel->name);
    leader_c->expected_game_state_sync_commands.emplace(0x6B00 | (c->lobby_client_id));
    leader_c->expected_game_state_sync_commands.emplace(0x6C00 | (c->lobby_client_id));
    leader_c->expected_game_state_sync_commands.emplace(0x6D00 | (c->lobby_client_id));
    leader_c->expected_game_state_sync_commands.emplace(0x6E00 | (c->lobby_client_id));
    c->log.info_f("Creating game join command queue");
    c->game_join_command_queue = std::make_unique<std::deque<Client::JoinCommand>>();
  } else {
    c->set_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_ITEM_STATE);
    c->set_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_ENEMY_AND_SET_STATE);
    c->set_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_OBJECT_STATE);
    c->set_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_FLAG_STATE);
    c->set_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_PLAYER_STATES);
  }
  send_command(c, 0x1D, 0x00);

  if (!is_v1_or_v2(c->version())) {
    send_command(c, 0xAC, 0x00);
  }
}

static void on_AC_V3_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);

  if (c->check_flag(Client::Flag::LOADING_RUNNING_JOINABLE_QUEST)) {
    on_joinable_quest_loaded(c);

  } else if (c->check_flag(Client::Flag::LOADING_QUEST)) {
    c->clear_flag(Client::Flag::LOADING_QUEST);
    c->log.info_f("LOADING_QUEST flag cleared");
    auto l = c->require_lobby();
    if (l->quest && send_quest_barrier_if_all_clients_ready(l)) {
      on_quest_loaded(l);
    }

  } else if (c->check_flag(Client::Flag::AWAITING_ENABLE_B2_QUEST) && !c->lobby.lock()) {
    send_command(c, 0xAC, 0x00);
  }
}

static void on_AA(std::shared_ptr<Client> c, Channel::Message& msg) {
  if (is_v1_or_v2(c->version())) {
    throw std::runtime_error("pre-V3 client sent update quest stats command");
  }

  const auto& cmd = check_size_t<C_SendQuestStatistic_V3_BB_AA>(msg.data);
  auto l = c->require_lobby();
  if (l->is_game() && l->quest.get()) {
    // TODO: Send the right value here. (When should we send label2?)
    send_quest_function_call(c, cmd.label1);
  }
}

static void on_D7_GC(std::shared_ptr<Client> c, Channel::Message& msg) {
  std::string filename(msg.data);
  phosg::strip_trailing_zeroes(filename);
  if (filename.find('/') != std::string::npos) {
    send_command(c, 0xD7, 0x00);
  } else {
    try {
      auto data = std::make_shared<std::string>(phosg::load_file("system/gba/" + filename));
      send_open_quest_file(c, "", filename, "", 0, QuestFileType::GBA_DEMO, data);
    } catch (const std::out_of_range&) {
      send_command(c, 0xD7, 0x00);
    } catch (const phosg::cannot_open_file&) {
      send_command(c, 0xD7, 0x00);
    }
  }
}

static void on_13_A7_V3_V4(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_WriteFileConfirmation_V3_BB_13_A7>(msg.data);
  bool is_download_quest = (msg.command == 0xA7);
  std::string filename = cmd.filename.decode();
  size_t chunk_to_send = msg.flag + V3_V4_QUEST_LOAD_MAX_CHUNKS_IN_FLIGHT;

  if (auto it = c->sending_files.find(filename); it != c->sending_files.end()) {
    const auto& file_data = it->second;
    size_t chunk_offset = chunk_to_send * 0x400;
    if (chunk_offset >= file_data->size()) {
      c->log.info_f("Done sending file {}", filename);
      c->sending_files.erase(it);
    } else {
      const void* chunk_data = file_data->data() + (chunk_to_send * 0x400);
      size_t chunk_size = std::min<size_t>(file_data->size() - chunk_offset, 0x400);
      send_quest_file_chunk(c, filename, chunk_to_send, chunk_data, chunk_size, is_download_quest);
    }
  }
}

static void on_61_98(std::shared_ptr<Client> c, Channel::Message& msg) {
  // 98 should only be sent when leaving a game, and we should leave the client in no lobby (they will send an 84 soon
  // afterward to choose a lobby).
  if (msg.command == 0x98) {
    // Clear all temporary state from the game
    c->delete_overlay();
    c->telepipe_lobby_id = 0;
    c->s->remove_client_from_lobby(c);
    c->clear_flag(Client::Flag::LOADING);
    c->clear_flag(Client::Flag::LOADING_QUEST);
    c->clear_flag(Client::Flag::LOADING_RUNNING_JOINABLE_QUEST);
    c->clear_flag(Client::Flag::LOADING_TOURNAMENT);
    c->clear_flag(Client::Flag::AT_BANK_COUNTER);
    c->clear_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_ITEM_STATE);
    c->clear_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_ENEMY_AND_SET_STATE);
    c->clear_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_OBJECT_STATE);
    c->clear_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_FLAG_STATE);
    c->clear_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_PLAYER_STATES);
  }

  auto player = c->character_file();

  switch (c->version()) {
    case Version::DC_NTE:
    case Version::DC_11_2000:
    case Version::DC_V1: {
      const auto& cmd = check_size_t<C_CharacterData_DCv1_61_98>(msg.data);
      c->v1_v2_last_reported_disp = std::make_unique<PlayerDispDataV123>(cmd.disp);
      player->inventory = cmd.inventory;
      player->disp = cmd.disp.to_v4(player->inventory.language, player->inventory.language);
      c->login->account->last_player_name = player->disp.visual.name.decode(player->inventory.language);
      break;
    }
    case Version::DC_V2: {
      const auto& cmd = check_size_t<C_CharacterData_DCv2_61_98>(msg.data, 0xFFFF);
      c->v1_v2_last_reported_disp = std::make_unique<PlayerDispDataV123>(cmd.disp);
      player->inventory = cmd.inventory;
      player->disp = cmd.disp.to_v4(player->inventory.language, player->inventory.language);
      player->battle_records.records = cmd.records.battle;
      c->import_challenge_records(cmd.records.challenge);
      player->replace_option_flag(OptionFlag::CHOICE_SEARCH_DISABLED, cmd.choice_search_disabled);
      player->choice_search_config = cmd.choice_search_config;
      c->login->account->last_player_name = player->disp.visual.name.decode(player->inventory.language);
      break;
    }
    case Version::PC_NTE:
    case Version::PC_V2: {
      const auto& cmd = check_size_t<C_CharacterData_PC_61_98>(msg.data, 0xFFFF);
      c->v1_v2_last_reported_disp = std::make_unique<PlayerDispDataV123>(cmd.disp);
      player->inventory = cmd.inventory;
      player->disp = cmd.disp.to_v4(player->inventory.language, player->inventory.language);
      player->battle_records.records = cmd.records.battle;
      c->import_challenge_records(cmd.records.challenge);
      player->replace_option_flag(OptionFlag::CHOICE_SEARCH_DISABLED, cmd.choice_search_disabled);
      player->choice_search_config = cmd.choice_search_config;
      c->import_blocked_senders(cmd.blocked_senders);
      if (cmd.auto_reply_enabled) {
        std::string auto_reply = msg.data.substr(sizeof(cmd));
        phosg::strip_trailing_zeroes(auto_reply);
        if (auto_reply.size() & 1) {
          auto_reply.push_back(0);
        }
        try {
          player->auto_reply.encode(tt_utf16_to_utf8(auto_reply), player->inventory.language);
        } catch (const std::runtime_error& e) {
          c->log.warning_f("Failed to decode auto-reply message: {}", e.what());
        }
        c->login->account->auto_reply_message = auto_reply;
      } else {
        player->auto_reply.clear();
        c->login->account->auto_reply_message.clear();
      }
      c->login->account->last_player_name = player->disp.visual.name.decode(player->inventory.language);
      break;
    }
    case Version::GC_NTE: {
      const auto& cmd = check_size_t<C_CharacterData_GCNTE_61_98>(msg.data, 0xFFFF);
      c->v1_v2_last_reported_disp = std::make_unique<PlayerDispDataV123>(cmd.disp);

      player->inventory = cmd.inventory;
      player->disp = cmd.disp.to_v4(player->inventory.language, player->inventory.language);
      player->battle_records.records = cmd.records.battle;
      c->import_challenge_records(cmd.records.challenge);
      player->replace_option_flag(OptionFlag::CHOICE_SEARCH_DISABLED, cmd.choice_search_disabled);
      player->choice_search_config = cmd.choice_search_config;
      c->import_blocked_senders(cmd.blocked_senders);
      if (cmd.auto_reply_enabled) {
        std::string auto_reply = msg.data.substr(sizeof(cmd), 0xAC);
        phosg::strip_trailing_zeroes(auto_reply);
        try {
          std::string encoded = tt_decode_marked(auto_reply, player->inventory.language, false);
          player->auto_reply.encode(encoded, player->inventory.language);
        } catch (const std::runtime_error& e) {
          c->log.warning_f("Failed to decode auto-reply message: {}", e.what());
        }
        c->login->account->auto_reply_message = auto_reply;
      } else {
        player->auto_reply.clear();
        c->login->account->auto_reply_message.clear();
      }
      c->login->account->last_player_name = player->disp.visual.name.decode(player->inventory.language);
      break;
    }

    case Version::GC_V3:
    case Version::GC_EP3_NTE:
    case Version::GC_EP3:
    case Version::XB_V3: {
      const C_CharacterData_V3_61_98* cmd;
      if (msg.flag == 4) { // Episode 3
        if (!is_ep3(c->version())) {
          throw std::runtime_error("non-Episode 3 client sent Episode 3 player data");
        }
        const auto* cmd3 = &check_size_t<C_CharacterData_Ep3_61_98>(msg.data);
        c->ep3_config = std::make_shared<Episode3::PlayerConfig>(cmd3->ep3_config);
        c->ep3_config->decrypt();
        c->log.info_f("Card count checksums are {}",
            c->ep3_config->card_count_checksums_correct() ? "correct" : "incorrect");
        c->log.info_f("Card rare tokens are {}", c->ep3_config->rare_tokens_correct() ? "correct" : "incorrect");
        cmd = reinterpret_cast<const C_CharacterData_V3_61_98*>(cmd3);
        if (specific_version_is_indeterminate(c->specific_version)) {
          c->set_specific_version(SPECIFIC_VERSION_GC_EP3_JP); // 3SJ0
        }
      } else {
        if (is_ep3(c->version())) {
          c->channel->version = Version::GC_EP3_NTE;
          c->log.info_f("Game version changed to GC_EP3_NTE");
          c->clear_flag(Client::Flag::ENCRYPTED_SEND_FUNCTION_CALL);
          if (specific_version_is_indeterminate(c->specific_version)) {
            c->set_specific_version(SPECIFIC_VERSION_GC_EP3_NTE); // 3SJT
          }
          c->convert_account_to_temporary_if_nte();
        }
        cmd = &check_size_t<C_CharacterData_V3_61_98>(msg.data, 0xFFFF);
      }

      player->inventory = cmd->inventory;
      player->disp = cmd->disp.to_v4(player->inventory.language, player->inventory.language);
      player->battle_records.records = cmd->records.battle;
      c->import_challenge_records(cmd->records.challenge);
      player->replace_option_flag(OptionFlag::CHOICE_SEARCH_DISABLED, cmd->choice_search_disabled);
      player->choice_search_config = cmd->choice_search_config;
      player->info_board.encode(cmd->info_board.decode(player->inventory.language), player->inventory.language);
      c->import_blocked_senders(cmd->blocked_senders);
      if (cmd->auto_reply_enabled) {
        std::string auto_reply = msg.data.substr(sizeof(cmd), 0xAC);
        phosg::strip_trailing_zeroes(auto_reply);
        try {
          std::string encoded = tt_decode_marked(auto_reply, player->inventory.language, false);
          player->auto_reply.encode(encoded, player->inventory.language);
        } catch (const std::runtime_error& e) {
          c->log.warning_f("Failed to decode auto-reply message: {}", e.what());
        }
        c->login->account->auto_reply_message = auto_reply;
      } else {
        player->auto_reply.clear();
        c->login->account->auto_reply_message.clear();
      }
      c->login->account->last_player_name = player->disp.visual.name.decode(player->inventory.language);
      break;
    }
    case Version::BB_V4: {
      const auto& cmd = check_size_t<C_CharacterData_BB_61_98>(msg.data, 0xFFFF);
      // Note: we don't copy several fields here because we already have them; the server's data is kept in sync with
      // the client's, and we sent the inventory, etc. to the client in the first place (which is not true on the other
      // versions)
      c->import_challenge_records(cmd.records.challenge);
      player->replace_option_flag(OptionFlag::CHOICE_SEARCH_DISABLED, cmd.choice_search_disabled);
      player->choice_search_config = cmd.choice_search_config;
      player->info_board = cmd.info_board;
      c->import_blocked_senders(cmd.blocked_senders);
      if (cmd.auto_reply_enabled) {
        std::string auto_reply = msg.data.substr(sizeof(cmd), 0xAC);
        phosg::strip_trailing_zeroes(auto_reply);
        if (auto_reply.size() & 1) {
          auto_reply.push_back(0);
        }
        try {
          player->auto_reply.encode(tt_utf16_to_utf8(auto_reply), player->inventory.language);
        } catch (const std::runtime_error& e) {
          c->log.warning_f("Failed to decode auto-reply message: {}", e.what());
        }
        c->login->account->auto_reply_message = auto_reply;
      } else {
        player->auto_reply.clear();
        c->login->account->auto_reply_message.clear();
      }
      c->login->account->last_player_name = player->disp.visual.name.decode(player->inventory.language);
      break;
    }
    default:
      throw std::logic_error("player data command not implemented for version");
  }
  player->inventory.decode_from_client(c->version());
  c->channel->language = player->inventory.language;
  c->login->account->save();

  c->update_channel_name();

  // If the player is BB and has just left a game, sync their save file to the client to make sure it's up to date
  if ((c->version() == Version::BB_V4) && (msg.command == 0x98)) {
    send_save_file_data_bb(c);
  }

  if (c->character_data_ready_promise) {
    c->character_data_ready_promise->set_value(GetPlayerInfoResult{
        .character = player,
        .ep3_character = nullptr,
        .is_full_info = false,
    });
    c->character_data_ready_promise.reset();
  }
}

static void on_30(std::shared_ptr<Client> c, Channel::Message& msg) {
  if (!c->character_data_ready_promise) {
    return;
  }
  if (!c->channel->connected()) {
    throw std::runtime_error("Client has already disconnected");
  }

  std::shared_ptr<PSOBBCharacterFile> ch;
  std::shared_ptr<PSOGCEp3CharacterFile::Character> ep3_ch;
  if (is_ep3(c->version())) {
    ep3_ch = (c->version() == Version::GC_EP3_NTE)
        ? std::make_shared<PSOGCEp3CharacterFile::Character>(msg.check_size_t<PSOGCEp3NTECharacter>())
        : std::make_shared<PSOGCEp3CharacterFile::Character>(msg.check_size_t<PSOGCEp3CharacterFile::Character>());

  } else {
    switch (c->version()) {
      case Version::DC_V2:
        ch = PSOBBCharacterFile::create_from_file(msg.check_size_t<PSODCV2CharacterFile::Character>());
        break;
      case Version::GC_NTE:
        ch = PSOBBCharacterFile::create_from_file(msg.check_size_t<PSOGCNTECharacterFileCharacter>());
        break;
      case Version::GC_V3:
        ch = PSOBBCharacterFile::create_from_file(msg.check_size_t<PSOGCCharacterFile::Character>());
        break;
      case Version::XB_V3:
        ch = PSOBBCharacterFile::create_from_file(msg.check_size_t<PSOXBCharacterFile::Character>());
        break;
      case Version::GC_EP3_NTE:
      case Version::GC_EP3:
        throw std::logic_error("Episode 3 case not handled correctly");
      case Version::DC_NTE:
      case Version::DC_11_2000:
      case Version::DC_V1:
      case Version::PC_NTE:
      case Version::PC_V2:
      case Version::BB_V4:
      default:
        throw std::logic_error("extended player data command not implemented for version");
    }
    ch->disp.visual.sh.version = 4;
    ch->disp.visual.sh.name_color_checksum = 0x00000000;
  }

  c->character_data_ready_promise->set_value(GetPlayerInfoResult{
      .character = std::move(ch),
      .ep3_character = std::move(ep3_ch),
      .is_full_info = true,
  });
  c->character_data_ready_promise.reset();
}

static asio::awaitable<void> on_6x_C9_CB(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 4, 0xFFFF);
  if ((msg.data.size() > 0x400) && (msg.command != 0x6C) && (msg.command != 0x6D)) {
    throw std::runtime_error("non-extended game command data size is too large");
  }
  co_await on_subcommand_multi(c, msg);
}

static asio::awaitable<void> on_06(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<SC_TextHeader_01_06_11_B0_EE>(msg.data, 0xFFFF);
  std::string text = msg.data.substr(sizeof(cmd));
  phosg::strip_trailing_zeroes(text);
  if (text.empty()) {
    co_return;
  }
  bool is_w = uses_utf16(c->version());
  if (is_w && (text.size() & 1)) {
    text.push_back(0);
  }

  auto l = c->lobby.lock();
  char private_flags = 0;
  if (is_ep3(c->version()) && l && l->is_ep3() && (text[0] != '\t')) {
    private_flags = text[0];
    text = text.substr(1);
  }

  try {
    text = tt_decode_marked(text, c->language(), is_w);
  } catch (const std::runtime_error& e) {
    c->log.warning_f("Failed to decode chat message: {}", e.what());
    send_text_message_fmt(c, "$C4Failed to decode\nchat message:\n{}", e.what());
    text.clear();
  }
  if (text.empty()) {
    co_return;
  }

  char command_sentinel = c->s->data->chat_command_sentinel
      ? c->s->data->chat_command_sentinel
      : ((c->version() == Version::DC_11_2000) ? '@' : '$');
  if ((text[0] == command_sentinel) && c->can_use_chat_commands()) {
    if (text[1] == command_sentinel) {
      text = text.substr(1);
    } else {
      co_await on_chat_command(c, text, true);
      co_return;
    }
  }

  if (!l || !c->can_chat) {
    co_return;
  }

  auto p = c->character_file();
  std::string from_name = p->disp.visual.name.decode(c->language());
  static const std::string whisper_text = "(whisper)";
  for (size_t x = 0; x < l->max_clients; x++) {
    if (l->clients[x]) {
      bool should_hide_contents = (!(l->check_flag(Lobby::Flag::IS_SPECTATOR_TEAM))) && (private_flags & (1 << x));
      const std::string& effective_text = should_hide_contents ? whisper_text : text;
      try {
        send_chat_message(l->clients[x], c->login->account->account_id, from_name, effective_text, private_flags);
      } catch (const std::runtime_error& e) {
        l->clients[x]->log.warning_f("Failed to encode chat message: {}", e.what());
      }
    }
  }
  for (const auto& watcher_l : l->watcher_lobbies) {
    for (size_t x = 0; x < watcher_l->max_clients; x++) {
      if (watcher_l->clients[x]) {
        try {
          send_chat_message(watcher_l->clients[x], c->login->account->account_id, from_name, text, private_flags);
        } catch (const std::runtime_error& e) {
          watcher_l->clients[x]->log.warning_f("Failed to encode chat message: {}", e.what());
        }
      }
    }
  }

  if (l->battle_record && l->battle_record->battle_in_progress()) {
    try {
      auto prepared_message = prepare_chat_data(
          c->version(),
          c->language(),
          c->lobby_client_id,
          p->disp.visual.name.decode(c->language()),
          text,
          private_flags);
      l->battle_record->add_chat_message(c->login->account->account_id, std::move(prepared_message));
    } catch (const std::runtime_error& e) {
      l->log.warning_f("Failed to encode chat message for battle record: {}", e.what());
    }
  }
}

static void on_E0_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);
  send_system_file_bb(c);
}

static void swap_files(const std::string& filename1, const std::string& filename2) {
  // TODO: It'd be nice to have error checking and such here
  bool file1_exists = std::filesystem::exists(filename1);
  bool file2_exists = std::filesystem::exists(filename2);
  if (file1_exists && file2_exists) {
    // There's no portable way to atomically swap files, so we have to do it non-atomically :|
    auto temp_filename = filename2 + ".tmp";
    rename(filename1.c_str(), temp_filename.c_str());
    rename(filename2.c_str(), filename1.c_str());
    rename(temp_filename.c_str(), filename2.c_str());
  } else if (file1_exists) {
    rename(filename1.c_str(), filename2.c_str());
  } else if (file2_exists) {
    rename(filename2.c_str(), filename1.c_str());
  }
}

static void on_E3_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  if (c->lobby.lock()) {
    throw std::runtime_error("Client sent BB E3 command while in a lobby or game");
  }

  if (msg.command == 0x01E3) {
    const auto& cmd = check_size_t<C_SwapCharacterFilePositions_Extension_BB_01E3>(msg.data);
    if (cmd.slot1 == cmd.slot2) {
      throw std::runtime_error("Swapped character slot numbers are equal");
    }
    if ((cmd.slot1 >= 0x80) || (cmd.slot2 >= 0x80)) {
      throw std::runtime_error("Client requested invalid character slot");
    }
    c->unload_character(false);

    swap_files(c->character_filename(cmd.slot1), c->character_filename(cmd.slot2));
    swap_files(c->bank_filename(cmd.slot1), c->bank_filename(cmd.slot2));

  } else {
    const auto& cmd = check_size_t<C_PlayerPreviewRequest_BB_E3>(msg.data);

    if (cmd.set_play_character) {
      c->unload_character(false);
      c->bb_character_index = cmd.character_index;
      c->bb_bank_character_index = cmd.character_index;
      send_approve_player_choice_bb(c);

    } else {
      if (!c->login) {
        c->channel->disconnect();
        return;
      }

      auto send_preview = [&c](size_t index) -> void {
        c->unload_character(false);
        c->bb_character_index = index;
        c->bb_bank_character_index = index;
        try {
          auto preview = c->character_file()->to_preview();
          send_player_preview_bb(c, c->bb_character_index, &preview);
        } catch (const std::exception& e) {
          // Player doesn't exist
          c->log.info_f("Can\'t load character data: {}", e.what());
          send_player_preview_bb(c, c->bb_character_index, nullptr);
        }
        c->unload_character(false);
      };

      if (msg.flag == 0) {
        if (cmd.character_index < 0 || cmd.character_index >= 0x80) {
          throw std::runtime_error("client requested invalid character slot");
        }
        send_preview(cmd.character_index);
      } else if (cmd.character_index == 0) {
        if (msg.flag >= 0x80) {
          throw std::runtime_error("client requested too many character slots");
        }

        for (size_t z = 0; z < msg.flag; z++) {
          send_preview(z);
        }
      }
    }
  }
}

static void on_E8_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  constexpr size_t max_count = sizeof(PSOBBGuildCardFile::entries) / sizeof(PSOBBGuildCardFile::Entry);
  constexpr size_t max_blocked_senders = sizeof(PSOBBGuildCardFile::blocked_senders) / sizeof(GuildCardBB);
  auto gcf = c->guild_card_file();
  bool should_save = false;
  switch (msg.command) {
    case 0x01E8: { // Check guild card file checksum
      const auto& cmd = check_size_t<C_GuildCardChecksum_01E8>(msg.data);
      uint32_t checksum = gcf->checksum();
      c->log.info_f("(Guild card file) Server checksum = {:08X}, client checksum = {:08X}", checksum, cmd.checksum);
      S_GuildCardChecksumResponse_BB_02E8 response = {(cmd.checksum != checksum), 0};
      send_command_t(c, 0x02E8, 0x00000000, response);
      break;
    }
    case 0x03E8: // Download guild card file
      check_size_v(msg.data.size(), 0);
      send_guild_card_header_bb(c);
      break;
    case 0x04E8: { // Add or replace guild card
      auto& new_gc = check_size_t<GuildCardBB>(msg.data);
      for (size_t z = 0; z < max_count; z++) {
        auto& gcf_entry = gcf->entries[z];
        if (!gcf_entry.data.present || (gcf_entry.data.guild_card_number == new_gc.guild_card_number)) {
          gcf_entry.data = new_gc;
          gcf_entry.unknown_a1.clear(0);
          c->log.info_f("Added or replaced guild card {} at position {}", new_gc.guild_card_number, z);
          should_save = true;
          break;
        }
      }
      break;
    }
    case 0x05E8: { // Delete guild card
      auto& cmd = check_size_t<C_DeleteGuildCard_BB_05E8_08E8>(msg.data);
      for (size_t z = 0; z < max_count; z++) {
        auto& gcf_entry = gcf->entries[z];
        if (gcf_entry.data.guild_card_number == cmd.guild_card_number) {
          c->log.info_f("Deleted guild card {} at position {}", cmd.guild_card_number, z);
          for (z = 0; z < max_count - 1; z++) {
            gcf_entry = gcf->entries[z + 1];
          }
          gcf->entries[max_count - 1].clear();
          should_save = true;
          break;
        }
      }
      break;
    }
    case 0x06E8: { // Update guild card
      auto& new_gc = check_size_t<GuildCardBB>(msg.data);
      for (size_t z = 0; z < max_count; z++) {
        auto& gcf_entry = gcf->entries[z];
        if (gcf_entry.data.guild_card_number == new_gc.guild_card_number) {
          gcf_entry.data = new_gc;
          c->log.info_f("Updated guild card {} at position {}", new_gc.guild_card_number, z);
          should_save = true;
        }
      }
      if (c->login && new_gc.guild_card_number == c->login->account->account_id) {
        c->character_file(true, false)->guild_card.description = new_gc.description;
        c->log.info_f("Updated character's guild card");
      }
      break;
    }
    case 0x07E8: { // Add blocked user
      auto& new_gc = check_size_t<GuildCardBB>(msg.data);
      for (size_t z = 0; z < max_blocked_senders; z++) {
        auto& gcf_blocked_senders = gcf->blocked_senders[z];
        if (!gcf_blocked_senders.present) {
          gcf_blocked_senders = new_gc;
          c->log.info_f("Added blocked guild card {} at position {}", new_gc.guild_card_number, z);
          c->blocked_senders.emplace(new_gc.guild_card_number);
          should_save = true;
          break;
        }
      }
      break;
    }
    case 0x08E8: { // Delete blocked user
      auto& cmd = check_size_t<C_DeleteGuildCard_BB_05E8_08E8>(msg.data);
      for (size_t z = 0; z < max_blocked_senders; z++) {
        auto& gcf_blocked_senders = gcf->blocked_senders[z];
        if (gcf_blocked_senders.guild_card_number == cmd.guild_card_number) {
          c->log.info_f("Deleted blocked guild card {} at position {}", cmd.guild_card_number, z);
          for (z = 0; z < max_blocked_senders - 1; z++) {
            gcf_blocked_senders = gcf->blocked_senders[z + 1];
          }
          gcf->blocked_senders[max_blocked_senders - 1].clear();
          c->blocked_senders.erase(cmd.guild_card_number);
          should_save = true;
          break;
        }
      }
      break;
    }
    case 0x09E8: { // Write comment
      auto& cmd = check_size_t<C_WriteGuildCardComment_BB_09E8>(msg.data);
      for (size_t z = 0; z < max_count; z++) {
        auto& gcf_entry = gcf->entries[z];
        if (gcf_entry.data.guild_card_number == cmd.guild_card_number) {
          gcf_entry.comment = cmd.comment;
          c->log.info_f("Updated comment on guild card {} at position {}", cmd.guild_card_number, z);
          should_save = true;
          break;
        }
      }
      break;
    }
    case 0x0AE8: { // Swap guild card positions in list
      auto& cmd = check_size_t<C_SwapGuildCardPositions_BB_0AE8>(msg.data);
      size_t index1 = max_count;
      size_t index2 = max_count;
      for (size_t z = 0; z < max_count; z++) {
        auto& gcf_entry = gcf->entries[z];
        if (gcf_entry.data.guild_card_number == cmd.guild_card_number1) {
          if (index1 >= max_count) {
            index1 = z;
          } else {
            throw std::runtime_error("guild card 1 appears multiple times in file");
          }
        }
        if (gcf_entry.data.guild_card_number == cmd.guild_card_number2) {
          if (index2 >= max_count) {
            index2 = z;
          } else {
            throw std::runtime_error("guild card 2 appears multiple times in file");
          }
        }
      }
      if ((index1 >= max_count) || (index2 >= max_count)) {
        throw std::runtime_error("player does not have both requested guild cards");
      }

      if (index1 != index2) {
        PSOBBGuildCardFile::Entry displaced_entry = gcf->entries[index1];
        gcf->entries[index1] = gcf->entries[index2];
        gcf->entries[index2] = displaced_entry;
        c->log.info_f("Swapped positions of guild cards {} and {}", cmd.guild_card_number1, cmd.guild_card_number2);
        should_save = true;
      }
      break;
    }
    default:
      throw std::invalid_argument("invalid command");
  }
  if (should_save) {
    c->save_guild_card_file();
  }
}

static void on_DC_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_GuildCardDataRequest_BB_03DC>(msg.data);
  if (cmd.cont) {
    send_guild_card_chunk_bb(c, cmd.chunk_index);
  }
}

static void on_EB_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);
  if (msg.command == 0x04EB) {
    send_stream_file_index_bb(c);
  } else if (msg.command == 0x03EB) {
    send_stream_file_chunk_bb(c, msg.flag);
  } else {
    throw std::invalid_argument("unimplemented command");
  }
}

static void on_EC_BB(std::shared_ptr<Client>, Channel::Message& msg) {
  msg.check_size_t<C_LeaveCharacterSelect_BB_00EC>();
}

static void on_E5_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<SC_PlayerPreview_CreateCharacter_BB_00E5>(msg.data);

  if (!c->login) {
    send_message_box(c, "$C6You are not logged in.");
    return;
  }

  if (c->character_file(false).get()) {
    throw std::runtime_error("player already exists");
  }

  c->bb_character_index = -1;
  c->bb_bank_character_index = -1;
  c->system_file(); // Ensure system file is loaded
  c->bb_character_index = cmd.character_index;
  c->bb_bank_character_index = cmd.character_index;

  bool should_send_approve = true;
  if (c->bb_connection_phase == 0x03) { // Dressing room
    try {
      c->character_file()->disp.visual.apply_dressing_room(cmd.preview.visual);
    } catch (const std::exception& e) {
      send_message_box(c, std::format("$C6Character could not be modified:\n{}", e.what()));
      should_send_approve = false;
    }
  } else {
    try {
      c->create_character_file(
          c->login->account->account_id, c->language(), cmd.preview.visual, c->s->data->level_table(c->version()));
      c->s->events.on_create_character(c->ev_source());
    } catch (const std::exception& e) {
      send_message_box(c, std::format("$C6New character could not be created:\n{}", e.what()));
      should_send_approve = false;
    }
  }

  if (should_send_approve) {
    send_approve_player_choice_bb(c);
  }
}

static void on_ED_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  auto sys = c->system_file();
  switch (msg.command) {
    case 0x01ED: {
      const auto& cmd = check_size_t<C_UpdateOptionFlags_BB_01ED>(msg.data);
      c->character_file(true, false)->option_flags = cmd.option_flags;
      break;
    }
    case 0x02ED: {
      const auto& cmd = check_size_t<C_UpdateSymbolChats_BB_02ED>(msg.data);
      c->character_file(true, false)->symbol_chats = cmd.symbol_chats;
      break;
    }
    case 0x03ED: {
      const auto& cmd = check_size_t<C_UpdateChatShortcuts_BB_03ED>(msg.data);
      c->character_file(true, false)->shortcuts = cmd.chat_shortcuts;
      break;
    }
    case 0x04ED: {
      const auto& cmd = check_size_t<C_UpdateKeyConfig_BB_04ED>(msg.data);
      sys->key_config = cmd.key_config;
      c->save_system_file();
      break;
    }
    case 0x05ED: {
      const auto& cmd = check_size_t<C_UpdatePadConfig_BB_05ED>(msg.data);
      sys->pad_config = cmd.pad_config;
      c->save_system_file();
      break;
    }
    case 0x06ED: {
      const auto& cmd = check_size_t<C_UpdateTechMenu_BB_06ED>(msg.data);
      c->character_file(true, false)->tech_menu_shortcut_entries = cmd.tech_menu;
      break;
    }
    case 0x07ED: {
      const auto& cmd = check_size_t<C_UpdateCustomizeMenu_BB_07ED>(msg.data);
      auto p = c->character_file();
      p->disp.default_customize_menu = cmd.default_menu;
      p->disp.photon_blast_customize_menu = cmd.photon_blast_menu;
      break;
    }
    case 0x08ED: {
      const auto& cmd = check_size_t<C_UpdateChallengeRecords_BB_08ED>(msg.data);
      c->import_challenge_records(cmd.records);
      break;
    }
    default:
      throw std::invalid_argument("unknown account command");
  }
}

static void on_E7_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<SC_SyncSaveFiles_BB_E7>(msg.data);

  // TODO: In the future, we shouldn't need to trust any of the client's data here. We should instead verify our copy
  // of the player against what the client sent, and alert on anything that's out of sync.
  auto p = c->character_file();
  p->challenge_records = cmd.char_file.challenge_records;
  *c->system_file() = cmd.system_file;
}

static void on_E2_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<S_SyncSystemFile_BB_E2>(msg.data);
  *c->system_file() = cmd.system_file;
  c->save_system_file();
  S_SystemFileCreated_00E1_BB out_cmd = {1};
  send_command_t(c, 0x00E1, 0x00000000, out_cmd);
}

static void on_DF_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  auto l = c->require_lobby();
  if (!l->is_game()) {
    throw std::runtime_error("challenge mode config command sent outside of game");
  }
  if (l->mode != GameMode::CHALLENGE) {
    throw std::runtime_error("challenge mode config command sent in non-challenge game");
  }
  if (!l->quest) {
    throw std::runtime_error("challenge mode config command sent with no quest loaded");
  }
  auto cp = l->require_challenge_params();

  switch (msg.command) {
    case 0x01DF: {
      const auto& cmd = check_size_t<C_SetChallengeModeStageNumber_BB_01DF>(msg.data);
      if (l->quest->gmeta.challenge_stage_number != static_cast<ssize_t>(cmd.stage)) {
        throw std::runtime_error("challenge stage number in quest metadata does not match index sent by client");
      }
      cp->stage_number = cmd.stage;
      l->log.info_f("(Challenge mode) Stage number set to {:02X}", cp->stage_number);
      break;
    }

    case 0x02DF: {
      const auto& cmd = check_size_t<C_SetChallengeModeCharacterTemplate_BB_02DF>(msg.data);
      auto leader_c = l->clients.at(l->leader_id);
      if (!leader_c) {
        throw std::logic_error("lobby has no leader");
      }
      if (leader_c != c) {
        throw std::runtime_error("non-leader sent 02DF command");
      }
      if (l->quest->gmeta.challenge_template_index != static_cast<ssize_t>(cmd.template_index)) {
        throw std::runtime_error("challenge template index in quest metadata does not match index sent by client");
      }

      for (auto& m : l->floor_item_managers) {
        m.clear();
      }

      for (const auto& lc : l->iter_clients()) {
        // See comment in on_quest_loaded about when the leader is responsible for creating challenge overlays vs. when
        // the server should do it at quest load time
        if (is_v4(lc->version())) {
          lc->change_bank(lc->bb_character_index);
        }
        lc->create_challenge_overlay(
            lc->version(), l->quest->gmeta.challenge_template_index, lc->s->data->level_table(lc->version()));
        lc->log.info_f("Created challenge overlay");
        l->assign_inventory_and_bank_item_ids(lc, true);
      }

      l->map_state->reset();
      break;
    }

    case 0x03DF: {
      const auto& cmd = check_size_t<C_SetChallengeModeDifficulty_BB_03DF>(msg.data);
      Difficulty cmd_difficulty = static_cast<Difficulty>(cmd.difficulty32.load());
      if (l->quest->gmeta.challenge_difficulty != cmd_difficulty) {
        throw std::runtime_error("challenge difficulty level in quest metadata does not match difficulty level sent by client");
      }
      if (l->difficulty != cmd_difficulty) {
        l->difficulty = cmd_difficulty;
        l->create_item_creator();
      }
      l->log.info_f("(Challenge mode) Difficulty set to {}", phosg::name_for_enum(l->difficulty));
      break;
    }

    case 0x04DF:
      // We ignore the value sent by the client (rather than checking it against the quest metadata) in case of
      // floating-point imprecision
      check_size_t<C_SetChallengeModeEXPMultiplier_BB_04DF>(msg.data);
      l->challenge_exp_multiplier = (l->quest->gmeta.challenge_exp_multiplier < 0)
          ? 1.0
          : l->quest->gmeta.challenge_exp_multiplier;
      l->log.info_f("(Challenge mode) EXP multiplier set to {:g}", l->challenge_exp_multiplier);
      break;

    case 0x05DF: {
      const auto& cmd = check_size_t<C_SetChallengeRankText_BB_05DF>(msg.data);
      cp->rank_color = cmd.rank_color;
      cp->rank_text = cmd.rank_text.decode();
      l->log.info_f("(Challenge mode) Rank text set to {} (color {:08X})", cp->rank_text, cp->rank_color);
      break;
    }

    case 0x06DF: {
      const auto& cmd = check_size_t<C_SetChallengeRankThreshold_BB_06DF>(msg.data);
      auto& threshold = cp->rank_thresholds[cmd.rank];
      threshold.bitmask = cmd.rank_bitmask;
      threshold.seconds = cmd.seconds;
      l->log.info_f("(Challenge mode) Rank {} threshold set to {} (bitmask {:08X})",
          char_for_challenge_rank(cmd.rank),
          phosg::format_duration(static_cast<uint64_t>(threshold.seconds) * 1000000),
          threshold.bitmask);
      break;
    }

    case 0x07DF: {
      const auto& cmd = check_size_t<C_CreateChallengeModeAwardItem_BB_07DF>(msg.data);
      auto p = c->character_file(true, false);
      auto& award_state = (l->episode == Episode::EP2)
          ? p->challenge_records.ep2_online_award_state
          : p->challenge_records.ep1_online_award_state;
      award_state.rank_award_flags |= cmd.rank_bitmask;
      // TODO: We should validate the item here somehow before allowing the client to create it
      p->add_item(cmd.item, *c->s->data->item_stack_limits(c->version()));
      l->on_item_id_generated_externally(cmd.item.id);

      std::string item_desc = c->s->data->describe_item(Version::BB_V4, cmd.item);
      c->s->events.on_challenge_prize(c->ev_source(), l->episode, cmd.prize_rank, cmd.item, item_desc);
      l->log.info_f("(Challenge mode) Item awarded to player {}: {}", c->lobby_client_id, item_desc);
      break;
    }
  }
}

static void on_89(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);

  c->lobby_arrow_color = msg.flag;
  auto l = c->lobby.lock();
  if (l) {
    send_arrow_update(l);
  }
}

static void on_40(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_GuildCardSearch_40>(msg.data);
  if (!c->login) {
    throw std::logic_error("Login required for 40 command");
  }
  if (cmd.searcher_guild_card_number != c->login->account->account_id) {
    throw std::runtime_error(std::format(
        "Client sent incorrect source Guild Card number ({:08X}) in card search",
        cmd.searcher_guild_card_number.load()));
  }

  std::shared_ptr<Client> result;
  try {
    result = c->s->find_client(nullptr, cmd.target_guild_card_number);
  } catch (const std::out_of_range&) {
  }

  if (result) {
    if (!result->blocked_senders.count(c->login->account->account_id)) {
      auto result_lobby = result->lobby.lock();
      if (result_lobby) {
        c->log.info_f("Guild Card search ({} for {}) found {}",
            cmd.searcher_guild_card_number.load(), cmd.target_guild_card_number.load(), result->channel->name);
        send_card_search_result(c, result, result_lobby);
      } else {
        c->log.info_f("Guild Card search ({} for {}) found {} but player is not in any lobby",
            cmd.searcher_guild_card_number.load(), cmd.target_guild_card_number.load(), result->channel->name);
      }
    } else {
      c->log.info_f("Guild Card search ({} for {}) found {} but searcher is blocked",
          cmd.searcher_guild_card_number.load(), cmd.target_guild_card_number.load(), result->channel->name);
    }
  } else {
    c->log.info_f("Guild Card search ({} for {}) did not find any player",
        cmd.searcher_guild_card_number.load(), cmd.target_guild_card_number.load());
  }
}

static void on_C0(std::shared_ptr<Client> c, Channel::Message&) {
  send_choice_search_choices(c);
}

static void on_C2(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_ChoiceSearchParams_C2_C3>(msg.data);
  auto p = c->character_file();
  p->replace_option_flag(OptionFlag::CHOICE_SEARCH_DISABLED, cmd.disabled);
  p->choice_search_config = cmd.config;
}

template <typename ResultT>
static void on_choice_search_t(std::shared_ptr<Client> c, const C_ChoiceSearchParams_C2_C3& cmd) {
  std::vector<ResultT> results;
  for (const auto& l : c->s->all_lobbies()) {
    for (const auto& lc : l->iter_clients()) {
      if (!lc->login || (lc->character_file()->option_flags & OptionFlag::CHOICE_SEARCH_DISABLED)) {
        continue;
      }

      bool is_match = true;
      for (const auto& cat : CHOICE_SEARCH_CATEGORIES) {
        int32_t setting = cmd.config.get_setting(cat.id);
        if (setting == -1) {
          continue;
        }
        try {
          if (!cat.client_matches(c, lc, setting)) {
            is_match = false;
            break;
          }
        } catch (const std::exception& e) {
          c->log.info_f("Error in Choice Search matching for category {}: {}", cat.name, e.what());
        }
      }

      if (is_match) {
        auto lp = lc->character_file();
        auto& result = results.emplace_back();
        result.guild_card_number = lc->login->account->account_id;
        result.name.encode(lp->disp.visual.name.decode(lc->language()), c->language());
        std::string info_string = std::format("{} Lv{}\n{}\n",
            name_for_char_class(lp->disp.visual.sh.char_class),
            static_cast<size_t>(lp->disp.stats.level + 1),
            name_for_section_id(lp->disp.visual.sh.section_id));
        result.info_string.encode(info_string, c->language());
        std::string location_string;
        if (l->is_game()) {
          location_string = std::format("{},,BLOCK01,{}", l->name, c->s->data->name);
        } else if (l->is_ep3()) {
          location_string = std::format("BLOCK01-C{:02},,BLOCK01,{}", l->lobby_id - 15, c->s->data->name);
        } else {
          location_string = std::format("BLOCK01-{:02},,BLOCK01,{}", l->lobby_id, c->s->data->name);
        }
        result.location_string.encode(location_string, c->language());
        result.reconnect_command_header.command = 0x19;
        result.reconnect_command_header.flag = 0x00;
        result.reconnect_command_header.size = sizeof(result.reconnect_command) + sizeof(result.reconnect_command_header);
        result.reconnect_command.address = c->s->data->connect_address_for_client(c);
        result.reconnect_command.port = c->s->data->game_server_port_for_version(c->version());
        result.meet_user.lobby_refs[0].menu_id = MenuID::LOBBY;
        result.meet_user.lobby_refs[0].item_id = l->lobby_id;
        result.meet_user.player_name1.encode(lp->disp.visual.name.decode(lc->language()), c->language());
        // The client can only handle 32 results
        if (results.size() >= 0x20) {
          break;
        }
      }
    }
  }

  if (results.empty()) {
    // There is a client bug that causes garbage to appear in the info window when the server returns no entries in
    // this command, since the client tries to display the first entry in the list even if the list contains "No
    // player". If the server sends no entries at all, the entry will uninitialized memory which can cause crashes on
    // v2, so we send a blank aentry to prevent this.
    auto& result = results.emplace_back();
    result.reconnect_command_header.command = 0x00;
    result.reconnect_command_header.flag = 0x00;
    result.reconnect_command_header.size = 0x0000;
    send_command_vt(c, 0xC4, 0, results);
  } else {
    send_command_vt(c, 0xC4, results.size(), results);
  }
}

static void on_C3(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<C_ChoiceSearchParams_C2_C3>(msg.data);
  switch (c->version()) {
      // DC V1 and the prototypes do not support this command
    case Version::DC_V2:
    case Version::GC_NTE:
    case Version::GC_V3:
    case Version::GC_EP3_NTE:
    case Version::GC_EP3:
    case Version::XB_V3:
      on_choice_search_t<S_ChoiceSearchResultEntry_DC_V3_C4>(c, cmd);
      break;
    case Version::PC_NTE:
    case Version::PC_V2:
      on_choice_search_t<S_ChoiceSearchResultEntry_PC_C4>(c, cmd);
      break;
    case Version::BB_V4:
      on_choice_search_t<S_ChoiceSearchResultEntry_BB_C4>(c, cmd);
      break;
    default:
      throw std::runtime_error("unimplemented versioned command");
  }
}

static void on_81(std::shared_ptr<Client> c, Channel::Message& msg) {
  std::string message;
  uint32_t to_guild_card_number;
  switch (c->version()) {
    case Version::DC_NTE:
    case Version::DC_11_2000:
    case Version::DC_V1:
    case Version::DC_V2:
    case Version::GC_NTE:
    case Version::GC_V3:
    case Version::GC_EP3_NTE:
    case Version::GC_EP3:
    case Version::XB_V3: {
      const auto& cmd = check_size_t<SC_SimpleMail_DC_V3_81>(msg.data);
      to_guild_card_number = cmd.to_guild_card_number;
      message = cmd.text.decode(c->language());
      break;
    }
    case Version::PC_NTE:
    case Version::PC_V2: {
      const auto& cmd = check_size_t<SC_SimpleMail_PC_81>(msg.data);
      to_guild_card_number = cmd.to_guild_card_number;
      message = cmd.text.decode(c->language());
      break;
    }
    case Version::BB_V4: {
      const auto& cmd = check_size_t<SC_SimpleMail_BB_81>(msg.data);
      to_guild_card_number = cmd.to_guild_card_number;
      message = cmd.text.decode(c->language());
      break;
    }
    default:
      throw std::logic_error("invalid game version");
  }

  std::shared_ptr<Client> target;
  try {
    target = c->s->find_client(nullptr, to_guild_card_number);
  } catch (const std::out_of_range&) {
  }

  if (!target || !target->login) {
    // TODO: We should store pending messages for accounts somewhere, and send them when the player signs on again.
    if (!c->blocked_senders.count(to_guild_card_number)) {
      try {
        auto target_account = c->s->account_index->from_account_id(to_guild_card_number);
        if (!target_account->auto_reply_message.empty()) {
          send_simple_mail(
              c, target_account->account_id, target_account->last_player_name, target_account->auto_reply_message);
        }
      } catch (const AccountIndex::missing_account&) {
      }
    }
    send_text_message(c, "$C6Player is offline");

  } else {
    // If the sender is blocked, don't forward the mail
    if (target->blocked_senders.count(c->login->account->account_id)) {
      return;
    }

    // If the target has auto-reply enabled, send the autoreply. Note that we also forward the message in this case.
    if (!c->blocked_senders.count(target->login->account->account_id)) {
      auto target_p = target->character_file();
      if (!target_p->auto_reply.empty()) {
        send_simple_mail(
            c,
            target->login->account->account_id,
            target_p->disp.visual.name.decode(target_p->inventory.language),
            target_p->auto_reply.decode(target_p->inventory.language));
      }
    }

    // Forward the message
    send_simple_mail(
        target, c->login->account->account_id, c->character_file()->disp.visual.name.decode(c->language()), message);
  }
}

static void on_D8(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);
  send_info_board(c);
}

static void on_D9(std::shared_ptr<Client> c, Channel::Message& msg) {
  phosg::strip_trailing_zeroes(msg.data);
  bool is_w = uses_utf16(c->version());
  if (is_w && (msg.data.size() & 1)) {
    msg.data.push_back(0);
  }
  try {
    c->character_file(true, false)->info_board.encode(tt_decode_marked(msg.data, c->language(), is_w), c->language());
  } catch (const std::runtime_error& e) {
    c->log.warning_f("Failed to decode info board message: {}", e.what());
  }
}

static void on_C7(std::shared_ptr<Client> c, Channel::Message& msg) {
  phosg::strip_trailing_zeroes(msg.data);
  bool is_w = uses_utf16(c->version());
  if (is_w && (msg.data.size() & 1)) {
    msg.data.push_back(0);
  }

  std::string message = tt_decode_marked(msg.data, c->language(), is_w);
  c->character_file(true, false)->auto_reply.encode(message, c->language());
  c->login->account->auto_reply_message = message;
  c->login->account->save();
}

static void on_C8(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);
  c->character_file(true, false)->auto_reply.clear();
  c->login->account->auto_reply_message.clear();
  c->login->account->save();
}

static void on_C6(std::shared_ptr<Client> c, Channel::Message& msg) {
  c->blocked_senders.clear();
  if (c->version() == Version::BB_V4) {
    const auto& cmd = check_size_t<C_SetBlockedSenders_BB_C6>(msg.data);
    c->import_blocked_senders(cmd.blocked_senders);
  } else {
    const auto& cmd = check_size_t<C_SetBlockedSenders_V3_C6>(msg.data);
    c->import_blocked_senders(cmd.blocked_senders);
  }
}

static void on_C9_XB(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);
  c->log.warning_f("Ignoring connection status change command ({:02X})", msg.flag);
}

std::shared_ptr<Lobby> create_game_generic(
    std::shared_ptr<Client> creator_c,
    const std::string& name,
    const std::string& password,
    Episode episode,
    GameMode mode,
    Difficulty difficulty,
    bool allow_v1,
    std::shared_ptr<Lobby> watched_lobby,
    std::shared_ptr<Episode3::BattleRecordPlayer> battle_player) {

  if ((episode != Episode::EP1) &&
      (episode != Episode::EP2) &&
      (episode != Episode::EP3) &&
      (episode != Episode::EP4)) {
    throw std::invalid_argument("incorrect episode number");
  }
  if (static_cast<size_t>(difficulty) > 3) {
    throw std::invalid_argument("incorrect difficulty level");
  }

  auto* s = creator_c->s;
  auto current_lobby = creator_c->require_lobby();
  size_t min_level = s->data->default_min_level_for_game(creator_c->version(), episode, difficulty);

  auto p = creator_c->character_file();
  if (!creator_c->login->account->check_flag(Account::Flag::FREE_JOIN_GAMES) && (min_level > p->disp.stats.level)) {
    // Note: We don't throw here because this is a situation players might encounter while playing the game normally
    std::string msg = std::format(
        "You must be level {}\nor above to play\nthis difficulty.", static_cast<size_t>(min_level + 1));
    send_lobby_message_box(creator_c, msg);
    return nullptr;
  }

  std::shared_ptr<Lobby> game = s->create_lobby(true);
  game->name = name;
  game->episode = episode;
  game->mode = mode;
  game->difficulty = difficulty;
  game->allowed_versions = s->data->compatibility_groups.at(static_cast<size_t>(creator_c->version()));
  static_assert(NUM_VERSIONS == 14, "Don't forget to update the group compatibility restrictions");
  if (!allow_v1 || (difficulty == Difficulty::ULTIMATE) || (mode == GameMode::CHALLENGE) || (mode == GameMode::SOLO)) {
    game->forbid_version(Version::DC_NTE);
    game->forbid_version(Version::DC_11_2000);
    game->forbid_version(Version::DC_V1);
  } else if (mode == GameMode::BATTLE) {
    game->forbid_version(Version::DC_NTE);
    game->forbid_version(Version::DC_11_2000);
    // v1 supports battle mode but not battle quests
  }
  switch (game->episode) {
    case Episode::NONE:
      throw std::logic_error("game episode not set at creation time");
    case Episode::EP1:
      for (Version v : ALL_VERSIONS) {
        if (is_ep3(v)) {
          game->forbid_version(v);
        }
      }
      break;
    case Episode::EP2:
      for (Version v : ALL_VERSIONS) {
        if (is_v1_or_v2(v) || is_ep3(v)) {
          game->forbid_version(v);
        }
      }
      break;
    case Episode::EP3:
      for (Version v : ALL_VERSIONS) {
        if (!is_ep3(v)) {
          game->forbid_version(v);
        }
      }
      break;
    case Episode::EP4:
      for (Version v : ALL_VERSIONS) {
        if (!is_v4(v)) {
          game->forbid_version(v);
        }
      }
      break;
  }

  if (creator_c->check_flag(Client::Flag::DEBUG_ENABLED)) {
    game->set_flag(Lobby::Flag::DEBUG);
  }
  if (creator_c->check_flag(Client::Flag::IS_CLIENT_CUSTOMIZATION)) {
    game->set_flag(Lobby::Flag::IS_CLIENT_CUSTOMIZATION);
  }

  while (game->floor_item_managers.size() < 0x12) {
    game->floor_item_managers.emplace_back(game->lobby_id, game->floor_item_managers.size());
  }

  if (s->data->behavior_enabled(s->data->cheat_mode_behavior)) {
    game->set_flag(Lobby::Flag::CHEATS_ENABLED);
  }
  if (!s->data->behavior_can_be_overridden(s->data->cheat_mode_behavior)) {
    game->set_flag(Lobby::Flag::CANNOT_CHANGE_CHEAT_MODE);
  }
  if (s->data->use_game_creator_section_id) {
    game->set_flag(Lobby::Flag::USE_CREATOR_SECTION_ID);
  }
  if (watched_lobby || battle_player) {
    game->set_flag(Lobby::Flag::IS_SPECTATOR_TEAM);
  }
  game->password = password;

  game->creator_section_id = p->disp.visual.sh.section_id;
  game->override_section_id = creator_c->override_section_id;
  if (game->mode == GameMode::CHALLENGE) {
    game->challenge_params = std::make_shared<Lobby::ChallengeParameters>();
  }
  if (creator_c->override_random_seed >= 0) {
    game->random_seed = creator_c->override_random_seed;
    game->log.info_f("Using random seed {:08X} from client override", game->random_seed);
  } else {
    game->random_seed = phosg::random_object<uint32_t>();
    game->log.info_f("Using random seed {:08X} from system generator", game->random_seed);
  }
  if (s->use_psov2_rand_crypt) {
    game->rand_crypt = std::make_shared<PSOV2Encryption>(game->random_seed);
    game->log.info_f("Using PSOV2Encryption for item generation", game->random_seed);
  } else {
    game->rand_crypt = std::make_shared<MT19937Generator>(game->random_seed);
    game->log.info_f("Using MT19937Generator for item generation", game->random_seed);
  }
  if (battle_player) {
    game->battle_player = battle_player;
    battle_player->set_lobby(game);
  }
  game->base_exp_multiplier = s->data->bb_global_exp_multiplier;
  game->exp_share_multiplier = s->data->exp_share_multiplier;

  const std::unordered_map<uint16_t, std::unique_ptr<ResourceDASM::Expression::Node>>* quest_flag_rewrites;
  switch (creator_c->version()) {
    case Version::DC_NTE:
    case Version::DC_11_2000:
    case Version::DC_V1:
    case Version::DC_V2:
    case Version::PC_NTE:
    case Version::PC_V2:
      quest_flag_rewrites = &s->data->quest_flag_rewrites_v1_v2;
      if (game->mode == GameMode::BATTLE) {
        game->drop_mode = s->data->default_drop_mode_v1_v2_battle;
        game->allowed_drop_modes = s->data->allowed_drop_modes_v1_v2_battle;
      } else if (game->mode == GameMode::CHALLENGE) {
        game->drop_mode = s->data->default_drop_mode_v1_v2_challenge;
        game->allowed_drop_modes = s->data->allowed_drop_modes_v1_v2_challenge;
      } else {
        game->drop_mode = s->data->default_drop_mode_v1_v2_normal;
        game->allowed_drop_modes = s->data->allowed_drop_modes_v1_v2_normal;
      }
      break;
    case Version::GC_NTE:
    case Version::GC_V3:
    case Version::XB_V3:
      quest_flag_rewrites = &s->data->quest_flag_rewrites_v3;
      if (game->mode == GameMode::BATTLE) {
        game->drop_mode = s->data->default_drop_mode_v3_battle;
        game->allowed_drop_modes = s->data->allowed_drop_modes_v3_battle;
      } else if (game->mode == GameMode::CHALLENGE) {
        game->drop_mode = s->data->default_drop_mode_v3_challenge;
        game->allowed_drop_modes = s->data->allowed_drop_modes_v3_challenge;
      } else {
        game->drop_mode = s->data->default_drop_mode_v3_normal;
        game->allowed_drop_modes = s->data->allowed_drop_modes_v3_normal;
      }
      break;
    case Version::GC_EP3_NTE:
    case Version::GC_EP3:
      quest_flag_rewrites = nullptr;
      game->drop_mode = ServerDropMode::DISABLED;
      game->allowed_drop_modes = (1 << static_cast<size_t>(game->drop_mode));
      break;
    case Version::BB_V4:
      quest_flag_rewrites = &s->data->quest_flag_rewrites_v4;
      if (game->mode == GameMode::BATTLE) {
        game->drop_mode = s->data->default_drop_mode_v4_battle;
        game->allowed_drop_modes = s->data->allowed_drop_modes_v4_battle;
      } else if (game->mode == GameMode::CHALLENGE) {
        game->drop_mode = s->data->default_drop_mode_v4_challenge;
        game->allowed_drop_modes = s->data->allowed_drop_modes_v4_challenge;
      } else {
        game->drop_mode = s->data->default_drop_mode_v4_normal;
        game->allowed_drop_modes = s->data->allowed_drop_modes_v4_normal;
      }
      // Disallow CLIENT mode on BB
      if (game->drop_mode == ServerDropMode::CLIENT) {
        throw std::logic_error("CLIENT mode not allowed on BB");
      }
      if (game->allowed_drop_modes & (1 << static_cast<size_t>(ServerDropMode::CLIENT))) {
        throw std::logic_error("CLIENT mode not allowed on BB");
      }
      break;
    default:
      throw std::logic_error("invalid quest script version");
  }
  game->create_item_creator(creator_c->version());

  game->event = current_lobby->event;
  game->block = 0xFF;
  game->max_clients = game->check_flag(Lobby::Flag::IS_SPECTATOR_TEAM) ? 12 : 4;
  game->min_level = min_level;
  game->max_level = 0xFFFFFFFF;
  if (watched_lobby) {
    game->watched_lobby = watched_lobby;
    watched_lobby->watcher_lobbies.emplace(game);
  }

  bool is_solo = (game->mode == GameMode::SOLO);

  if (game->mode == GameMode::CHALLENGE) {
    game->rare_enemy_rates = s->data->rare_enemy_rates_challenge;
  } else {
    game->rare_enemy_rates = s->data->rare_enemy_rates(game->difficulty);
  }

  if (game->episode != Episode::EP3) {
    // GC NTE ignores the passed-in variations and always uses all zeroes
    if (creator_c->version() == Version::GC_NTE) {
      game->variations = Variations();
      game->log.info_f("Base version is GC_NTE; using blank variations");
    } else if (creator_c->override_variations) {
      game->variations = *creator_c->override_variations;
      creator_c->override_variations.reset();
      auto vars_str = game->variations.str();
      game->log.info_f("Using variations from client override: {}", vars_str);
    } else {
      auto sdt = s->data->set_data_table(creator_c->version(), game->episode, game->mode, game->difficulty);
      game->variations = sdt->generate_variations(game->episode, is_solo, game->rand_crypt);
      auto vars_str = game->variations.str();
      game->log.info_f("Using random variations: {}", vars_str);
    }
  } else { // Ep3
    game->variations = Variations();
    game->ep3_ex_result_values = game->s->data->ep3_default_ex_values;
  }
  game->load_maps(); // Load free-play maps

  // The game's quest flags are inherited from the creator, if known
  if (creator_c->version() == Version::BB_V4) {
    game->quest_flag_values = std::make_unique<QuestFlags>(p->quest_flags);
    game->quest_flags_known = nullptr;
  } else {
    game->quest_flag_values = std::make_unique<QuestFlags>();
    game->quest_flags_known = std::make_unique<QuestFlags>();
  }

  if (quest_flag_rewrites && !quest_flag_rewrites->empty()) {
    ExpressionEnvironment env{
        .num_players = 1,
        .section_id = game->effective_section_id(),
        .event = game->event,
        .v1_present = is_v1(creator_c->version()),
        .difficulty = game->difficulty,
        .quest_flags = &p->quest_flags,
        .challenge_records = &p->challenge_records,
        .team = creator_c->team().get(),
    };
    for (const auto& it : *quest_flag_rewrites) {
      bool should_set = env.evaluate(*it.second);
      game->log.info_f("Overriding quest flag {:04X} = {}", it.first, should_set ? "true" : "false");
      if (should_set) {
        game->quest_flag_values->set(game->difficulty, it.first);
      } else {
        game->quest_flag_values->clear(game->difficulty, it.first);
      }
      if (game->quest_flags_known) {
        game->quest_flags_known->set(game->difficulty, it.first);
      }
    }
    creator_c->set_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_FLAG_STATE);
  }

  game->switch_flags = std::make_unique<SwitchFlags>();
  return game;
}

static void on_0C_C1_E7_EC(std::shared_ptr<Client> c, Channel::Message& msg) {
  std::shared_ptr<Lobby> game;

  if (is_pre_v1(c->version())) {
    const auto& cmd = check_size_t<C_CreateGame_DCNTE>(msg.data);
    game = create_game_generic(
        c,
        cmd.name.decode(c->language()),
        cmd.password.decode(c->language()),
        Episode::EP1,
        GameMode::NORMAL,
        Difficulty::NORMAL,
        true);

  } else if ((c->version() == Version::PC_NTE) || (c->version() == Version::PC_V2)) {
    const auto& cmd = check_size_t<C_CreateGame_PC_C1>(msg.data);
    GameMode mode = GameMode::NORMAL;
    if (cmd.battle_mode) {
      mode = GameMode::BATTLE;
    } else if (cmd.challenge_mode) {
      mode = GameMode::CHALLENGE;
    }
    game = create_game_generic(
        c,
        cmd.name.decode(c->language()),
        cmd.password.decode(c->language()),
        Episode::EP1,
        mode,
        cmd.difficulty,
        true);

  } else if (!is_v4(c->version())) {
    const auto& cmd = check_size_t<C_CreateGame_DC_V3_0C_C1_Ep3_EC>(msg.data);

    // Only allow E7/EC from Ep3 clients
    bool client_is_ep3 = is_ep3(c->version());
    if (((msg.command & 0xF0) == 0xE0) != client_is_ep3) {
      throw std::runtime_error("invalid command");
    }

    Episode episode = Episode::NONE;
    bool allow_v1 = false;
    if (is_v1_or_v2(c->version()) && (c->version() != Version::GC_NTE)) {
      allow_v1 = (cmd.episode == 0);
      episode = Episode::EP1;
    } else if (client_is_ep3) {
      episode = Episode::EP3;
    } else { // XB/GC non-Ep3
      episode = cmd.episode == 2 ? Episode::EP2 : Episode::EP1;
    }

    GameMode mode = GameMode::NORMAL;
    bool spectators_forbidden = false;
    if (cmd.battle_mode) {
      mode = GameMode::BATTLE;
    }
    if (cmd.challenge_mode) {
      if (client_is_ep3) {
        spectators_forbidden = true;
      } else {
        mode = GameMode::CHALLENGE;
      }
    }

    std::shared_ptr<Lobby> watched_lobby;
    if (msg.command == 0xE7) {
      if (cmd.menu_id != MenuID::GAME) {
        throw std::runtime_error("incorrect menu ID");
      }
      watched_lobby = c->s->find_lobby(cmd.item_id);
      if (!watched_lobby) {
        send_lobby_message_box(c, "$C7This game no longer\nexists");
        return;
      }
      if (watched_lobby->check_flag(Lobby::Flag::SPECTATORS_FORBIDDEN)) {
        send_lobby_message_box(c, "$C7This game does not\nallow spectators");
        return;
      }
    }

    game = create_game_generic(
        c,
        cmd.name.decode(c->language()),
        cmd.password.decode(c->language()),
        episode,
        mode,
        cmd.difficulty,
        allow_v1,
        watched_lobby);
    if (game && (game->episode == Episode::EP3) && spectators_forbidden) {
      game->set_flag(Lobby::Flag::SPECTATORS_FORBIDDEN);
    }

  } else { // BB_V4
    const auto& cmd = check_size_t<C_CreateGame_BB_C1>(msg.data);

    GameMode mode = GameMode::NORMAL;
    if (cmd.battle_mode) {
      mode = GameMode::BATTLE;
    } else if (cmd.challenge_mode) {
      mode = GameMode::CHALLENGE;
    } else if (cmd.solo_mode) {
      mode = GameMode::SOLO;
    }

    Episode episode;
    switch (cmd.episode) {
      case 1:
        episode = Episode::EP1;
        break;
      case 2:
        episode = Episode::EP2;
        break;
      case 3:
        episode = Episode::EP4;
        break;
      default:
        throw std::runtime_error("invalid episode number");
    }

    game = create_game_generic(
        c, cmd.name.decode(c->language()), cmd.password.decode(c->language()), episode, mode, cmd.difficulty);
  }

  if (game) {
    c->s->change_client_lobby(c, game);
    c->set_flag(Client::Flag::LOADING);
    c->log.info_f("LOADING flag set");

    // There is a bug in DC NTE and 11/2000 that causes them to assign item IDs twice when joining a game. If there are
    // other players in the game, this isn't an issue because the equivalent of the 6x6D command resets the next item
    // ID before the second assignment, so the item IDs stay in sync with the server. If there was no one else in the
    // game, however (as in this case, when it was just created), we need to artificially change the next item IDs
    // during the client's loading procedure.
    if (is_pre_v1(c->version())) {
      c->set_flag(Client::Flag::SHOULD_SEND_ARTIFICIAL_ITEM_STATE);
    }
  }
}

static void on_8A(std::shared_ptr<Client> c, Channel::Message& msg) {
  if (c->version() == Version::DC_NTE) {
    const auto& cmd = check_size_t<C_ConnectionInfo_DCNTE_8A>(msg.data);
    c->hardware_id = cmd.hardware_id;
    set_console_client_flags(c, cmd.sub_version);
    send_command(c, 0x8A, 0x01);

  } else {
    check_size_v(msg.data.size(), 0);
    auto l = c->lobby.lock();
    if (!l) {
      if (c->check_flag(Client::Flag::AWAITING_ENABLE_B2_QUEST)) {
        send_lobby_name(c, "");
      } else {
        throw std::runtime_error("received 8A command from client not in any lobby");
      }
    } else {
      send_lobby_name(c, l->name);
    }
  }
}

static void on_6F(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);

  auto l = c->lobby.lock();
  if (!l) {
    if (!c->check_flag(Client::Flag::AWAITING_ENABLE_B2_QUEST)) {
      throw std::runtime_error("client is not in any lobby and is not awaiting a patch enabler quest");
    }

    std::shared_ptr<const Quest> q;
    try {
      int64_t quest_num = c->s->data->enable_send_function_call_quest_numbers.at(c->specific_version);
      q = c->s->data->quest_index->get(quest_num);
    } catch (const std::out_of_range&) {
      throw std::logic_error("cannot find patch enable quest after it was previously found during login");
    }
    auto var = q->find_variant(c->version(), Language::ENGLISH);
    if (!var) {
      throw std::logic_error("cannot find patch enable quest version after it was previously found during login");
    }
    send_quest_variant(c, q, *var);
  }
  // Now l is not null

  if (!l->is_game()) {
    throw std::runtime_error("client sent ready command outside of game");
  }

  // Episode 3 sends a 6F after a CAx21 (end battle) command, so we shouldn't reassign the item IDs again in that case
  // (even though item IDs really don't matter for Ep3)
  if (c->check_flag(Client::Flag::LOADING)) {
    c->clear_flag(Client::Flag::LOADING);
    c->log.info_f("LOADING flag cleared");

    // The client sends 6F when it has created its TObjPlayer and assigned its item IDs. For the leader, however, this
    // happens before any inbound commands are processed, so we already did it when the client was added to the lobby.
    // So, we only assign item IDs here if the client is not the leader.
    if ((msg.command == 0x006F) && (c->lobby_client_id != l->leader_id)) {
      l->assign_inventory_and_bank_item_ids(c, true);
    }
  }

  // DC NTE creates players in the invisible state by default; if the joiner is not DC NTE, it won't send 6x23 to make
  // itself visible, so we have to do it
  for (const auto& lc : l->iter_clients_except(c)) {
    if (is_pre_v1(lc->version())) {
      G_EntityIDHeader cmd = {
          translate_subcommand_number(lc->version(), Version::BB_V4, 0x23), 0x01, c->lobby_client_id};
      send_command_t(lc, 0x60, 0x00, cmd);
    }
  }

  if (l->ep3_server && l->ep3_server->battle_finished) {
    l->log.info_f("Deleting Episode 3 server state");
    l->ep3_server.reset();
  }

  if (c->version() == Version::GC_EP3) {
    // Client has loaded into the Morgue or spectator waiting room; the HUD object with the metadata does not exist
    c->ep3_game_metadata_text.clear();
  }

  if (c->check_flag(Client::Flag::DEBUG_ENABLED)) {
    std::string variations_str;
    for (size_t z = 0; z < l->variations.entries.size(); z++) {
      const auto& e = l->variations.entries[z];
      variations_str += std::format(" {:X}{:X}", e.layout, e.entities);
    }
    char type_ch = dynamic_pointer_cast<DisabledRandomGenerator>(l->rand_crypt).get()
        ? 'X'
        : dynamic_pointer_cast<MT19937Generator>(l->rand_crypt).get()
        ? 'M'
        : dynamic_pointer_cast<PSOV2Encryption>(l->rand_crypt).get()
        ? 'L'
        : '?';
    send_text_message_fmt(c, "Rare seed: {:08X}/{:c}\nVariations:{}\n", l->random_seed, type_ch, variations_str);
  }

  if (c->version() == Version::BB_V4) {
    send_set_exp_multiplier(l);
    send_update_team_reward_flags(c);
    send_all_nearby_team_metadatas_to_client(c, false);

    // On BB, send the joinable quest file as soon as the client is ready (6F). On other versions, we send joinable
    // quests in the 99 handler instead, since we need to wait for the client's save to complete. BB sends 016F when
    // the client is done loading a quest. In that case, we shouldn't send the quest to them again!
    if ((msg.command == 0x006F) && l->check_flag(Lobby::Flag::JOINABLE_QUEST_IN_PROGRESS)) {
      if (!l->quest) {
        throw std::runtime_error("JOINABLE_QUEST_IN_PROGRESS is set, but lobby has no quest");
      }
      const auto* var = l->quest->find_variant(c->version(), c->language());
      if (!var) {
        throw std::runtime_error("JOINABLE_QUEST_IN_PROGRESS is set, but lobby has no quest for client version");
      }
      send_quest_variant(c, l->quest, *var);
      c->set_flag(Client::Flag::LOADING_RUNNING_JOINABLE_QUEST);
      c->log.info_f("LOADING_RUNNING_JOINABLE_QUEST flag set");

    } else if ((msg.command == 0x016F) && c->check_flag(Client::Flag::LOADING_RUNNING_JOINABLE_QUEST)) {
      c->clear_flag(Client::Flag::LOADING_RUNNING_JOINABLE_QUEST);
      c->log.info_f("LOADING_RUNNING_JOINABLE_QUEST flag cleared");
    }
    send_rare_enemy_index_list(c, l->map_state->bb_rare_enemy_indexes);
  }

  // Handle initial commands for spectator teams
  auto watched_lobby = l->watched_lobby.lock();
  if (l->battle_player && l->check_flag(Lobby::Flag::START_BATTLE_PLAYER_IMMEDIATELY)) {
    l->battle_player->start();
  } else if (watched_lobby && watched_lobby->ep3_server) {
    if (!watched_lobby->ep3_server->battle_finished) {
      watched_lobby->ep3_server->send_commands_for_joining_spectator(c->channel);
    }
  }

  send_server_time(c);

  // If there are more players to bring in, try to do so
  c->disconnect_hooks.erase(ADD_NEXT_CLIENT_DISCONNECT_HOOK_NAME);
  add_next_game_client(l);
}

static void on_99(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);

  // This is an odd place to send 6xB4x52, but there's a reason for it. If the client receives 6xB4x52 before the
  // battlefield HUD loads, it won't set the spectator count or top-bar text. But the client doesn't send anything when
  // it's done loading the battlefield, so we have to have some other way of knowing when it's ready. We do this by
  // sending a B1 (server time) command immediately after the 6xB4x05 or 6xB4x3B commands, which allows us to delay
  // sending the 6xB4x52 until the server responds with a 99 command after loading is done.
  auto l = c->lobby.lock();
  if (l && l->is_game() && l->is_ep3()) {
    auto effective_l = l->check_flag(Lobby::Flag::IS_SPECTATOR_TEAM) ? l->watched_lobby.lock() : l;
    if (effective_l && effective_l->ep3_server && !effective_l->ep3_server->battle_finished) {
      send_ep3_update_game_metadata(c);
    }
  }

  // See the comment in on_6F about why we do this here, but only for non-BB versions.
  if (l && l->check_flag(Lobby::Flag::JOINABLE_QUEST_IN_PROGRESS) && (c->version() != Version::BB_V4)) {
    if (!l->quest) {
      throw std::runtime_error("JOINABLE_QUEST_IN_PROGRESS is set, but lobby has no quest");
    }
    const auto* var = l->quest->find_variant(c->version(), c->language());
    if (!var) {
      throw std::runtime_error("JOINABLE_QUEST_IN_PROGRESS is set, but lobby has no quest for client version");
    }
    send_quest_variant(c, l->quest, *var);
    c->set_flag(Client::Flag::LOADING_RUNNING_JOINABLE_QUEST);
    c->log.info_f("LOADING_RUNNING_JOINABLE_QUEST flag set");

    // On v1 and v2, there is no confirmation when the client is done downloading the quest file, so just set the in-
    // quest state immediately. On v3 and later, we do this when we receive the AC command.
    // TODO: This might not work for GC NTE, since we wait for file chunk confirmations but there is no AC command.
    if (is_v1_or_v2(c->version())) {
      on_joinable_quest_loaded(c);
    }
  }

  // If enable_save_if_needed is waiting, unblock it.
  if (c->enable_save_promise) {
    c->enable_save_promise->set_value();
    c->enable_save_promise.reset();
  }
}

static void on_D0_V3_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  const auto& cmd = check_size_t<SC_TradeItems_D0_D3>(msg.data);

  if (c->pending_item_trade) {
    throw std::runtime_error("player started a trade when one is already pending");
  }
  if (cmd.item_count > 0x20) {
    throw std::runtime_error("invalid item count in trade items command");
  }

  auto l = c->require_lobby();
  if (!l->is_game()) {
    throw std::runtime_error("trade command received in non-game lobby");
  }
  auto target_c = l->clients.at(cmd.target_client_id);
  if (!target_c) {
    throw std::runtime_error("trade command sent to missing player");
  }

  auto p = c->character_file();
  bool is_bb = (c->version() == Version::BB_V4);
  const auto& stack_limits = *c->s->data->item_stack_limits(c->version());

  // Build the trade data and validate each item
  auto trade = std::make_unique<Client::PendingItemTrade>();
  trade->other_client_id = cmd.target_client_id;
  std::unordered_set<uint32_t> item_ids;
  for (size_t x = 0; x < cmd.item_count; x++) {
    ItemData& traded_item = trade->items.emplace_back(cmd.item_datas[x]);
    traded_item.decode_for_version(c->version());

    if (traded_item.data1[0] != 0x04) { // Not Meseta
      // On BB, the trade lists contain valid item IDs, so we check if it contains duplicates and also look up the
      // items by ID. On non-BB, the item IDs are all 0xFFFFFFFF, so we can't check for duplicates and have to look up
      // the items by data instead
      if (is_bb && !item_ids.emplace(traded_item.id).second) {
        throw std::runtime_error(std::format("Duplicate item {:08X} in trade item list", traded_item.id));
      }
      ssize_t item_index = is_bb
          ? p->inventory.find_item_if_exists(traded_item.id)
          : p->inventory.find_item_stack(traded_item, stack_limits);
      if (item_index < 0) {
        throw std::runtime_error(std::format("Item {:08X} missing from inventory", traded_item.id));
      }
      const auto& inv_item = p->inventory.items[item_index].data;
      size_t inv_stack_size = inv_item.stack_size(stack_limits);
      size_t trade_stack_size = traded_item.stack_size(stack_limits);
      if (inv_stack_size < trade_stack_size) {
        throw std::runtime_error(std::format("Player has fewer of item {:08X} ({}) then they are trading away ({})",
            traded_item.id, inv_stack_size, trade_stack_size));
      }

      // Use the item data from the client's inventory, in case it was maliciously altered in the D0 command
      traded_item = inv_item;
      if (trade_stack_size < inv_stack_size) {
        traded_item.data1[5] = trade_stack_size;
      }
      c->log.info_f("Added trade item {} from inventory item {}", traded_item.hex(), inv_item.hex());

    } else { // Meseta
      if (p->disp.stats.meseta < traded_item.data2d) {
        throw std::runtime_error(std::format("Player has less Meseta ({}) than they are trading away ({})",
            p->disp.stats.meseta, traded_item.data2d));
      }
      c->log.info_f("Added trade item {} as Meseta", traded_item.hex());
    }
  }

  // The trade is valid; assign it to the client
  c->log.info_f("All trade items are valid");
  c->pending_item_trade = std::move(trade);

  // If the other player has a pending trade as well, assume this is the second half of the trade sequence, and send a
  // D1 to both clients (which should cause them to delete the appropriate inventory items and send D2s). If the other
  // player does not have a pending trade, assume this is the first half of the trade sequence, and send a D1 only to
  // the target player (to request its D0 command). See the description of the D0 command in CommandFormats.hh for more
  // information on how this sequence is supposed to work.
  send_command(target_c, 0xD1, 0x00);
  if (target_c->pending_item_trade) {
    send_command(c, 0xD1, 0x00);
  }
}

static void on_D2_V3_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);

  if (!c->pending_item_trade) {
    throw std::runtime_error("player executed a trade with none pending");
  }

  auto l = c->require_lobby();
  if (!l->is_game()) {
    throw std::runtime_error("trade command received in non-game lobby");
  }
  auto target_c = l->clients.at(c->pending_item_trade->other_client_id);
  if (!target_c) {
    throw std::runtime_error("target player is missing");
  }
  if (!target_c->pending_item_trade) {
    throw std::runtime_error("player executed a trade with no other side pending");
  }
  if (target_c->pending_item_trade->other_client_id != c->lobby_client_id) {
    throw std::runtime_error("player executed an asymmetric trade");
  }

  auto complete_trade_for_side = [l](std::shared_ptr<Client> c, std::shared_ptr<Client> other_c) -> void {
    if (c->version() == Version::BB_V4) {
      const auto& stack_limits = *l->s->data->item_stack_limits(c->version());

      // On BB, the server generates the delete/create item commands
      auto p = c->character_file();
      auto other_p = other_c->character_file();

      // Delete items that are being given away
      for (const auto& item : c->pending_item_trade->items) {
        size_t amount = (item.data1[0] == 0x04) ? item.data2d.load() : item.stack_size(stack_limits);
        if (item.id == c->bb_identify_result.id) {
          c->bb_identify_result.id = 0xFFFFFFFF;
        }
        p->remove_item(item.id, amount, stack_limits);

        // This is a special case: when the trade is executed, the client deletes the traded items from its own
        // inventory automatically, so we should NOT send the 6x29 to that client; we should only send it to the other
        // clients in the game.
        G_DeleteInventoryItem_6x29 cmd = {{0x29, 0x03, c->lobby_client_id}, item.id, amount};
        for (const auto& lc : l->iter_clients_except(c)) {
          send_command_t(lc, 0x60, 0x00, cmd);
        }
      }

      for (const auto& trade_item : other_c->pending_item_trade->items) {
        ItemData added_item = trade_item;
        added_item.id = l->generate_item_id(c->lobby_client_id);
        p->add_item(added_item, stack_limits);
        send_create_inventory_item_to_lobby(c, c->lobby_client_id, added_item);
      }
      send_command(c, 0xD3, 0x00);

    } else {
      // On V3, the client will handle it; we just have to forward the other client's trade list
      send_execute_item_trade(c, other_c->pending_item_trade->items);
    }

    send_command(c, 0xD4, 0x01);
  };

  c->pending_item_trade->confirmed = true;
  if (target_c->pending_item_trade->confirmed) {
    complete_trade_for_side(c, target_c);
    complete_trade_for_side(target_c, c);
    c->pending_item_trade.reset();
    target_c->pending_item_trade.reset();
  }
}

static void on_D4_V3_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);

  // Annoyingly, if the other client disconnects at a certain point during the trade sequence, the client can get into
  // a state where it sends this command many times in a row. To deal with this, we just do nothing if the client has
  // no trade pending.
  if (!c->pending_item_trade) {
    return;
  }
  uint8_t other_client_id = c->pending_item_trade->other_client_id;
  c->pending_item_trade.reset();
  send_command(c, 0xD4, 0x00);

  // Cancel the other side of the trade too, if it's open
  auto l = c->require_lobby();
  if (!l->is_game()) {
    throw std::runtime_error("trade command received in non-game lobby");
  }
  auto target_c = l->clients.at(other_client_id);
  if (!target_c ||
      !target_c->pending_item_trade ||
      (target_c->pending_item_trade->other_client_id != c->lobby_client_id)) {
    return;
  }
  target_c->pending_item_trade.reset();
  send_command(target_c, 0xD4, 0x00);
}

static void on_EE_Ep3(std::shared_ptr<Client> c, Channel::Message& msg) {
  if (!is_ep3(c->version())) {
    throw std::runtime_error("non-Ep3 client sent card trade command");
  }
  auto l = c->require_lobby();
  if (!l->is_game() || !l->is_ep3()) {
    throw std::runtime_error("client sent card trade command outside of Ep3 game");
  }

  if (msg.flag == 0xD0) {
    auto& cmd = check_size_t<SC_TradeCards_Ep3_EE_FlagD0_FlagD3>(msg.data);

    if (c->pending_card_trade) {
      throw std::runtime_error("player started a card trade when one is already pending");
    }
    if (cmd.entry_count > 4) {
      throw std::runtime_error("invalid entry count in card trade command");
    }

    auto target_c = l->clients.at(cmd.target_client_id);
    if (!target_c) {
      throw std::runtime_error("card trade command sent to missing player");
    }
    if (!is_ep3(target_c->version())) {
      throw std::runtime_error("card trade target is not Episode 3");
    }

    c->pending_card_trade = std::make_unique<Client::PendingCardTrade>();
    c->pending_card_trade->other_client_id = cmd.target_client_id;
    for (size_t x = 0; x < cmd.entry_count; x++) {
      c->pending_card_trade->card_to_count.emplace_back(
          std::make_pair(cmd.entries[x].card_type, cmd.entries[x].count));
    }

    // If the other player has a pending trade as well, assume this is the second half of the trade sequence, and send
    // an EE D1 to both clients. If the other player does not have a pending trade, assume this is the first half of
    // the trade sequence, and send an EE D1 only to the target player (to request its EE D0 command). See the
    // description of the D0 command in CommandFormats.hh for more information on how this sequence is supposed to
    // work. (The EE D0 command is analogous to Episodes 1&2's D0 command.)
    S_AdvanceCardTradeState_Ep3_EE_FlagD1 resp = {0};
    send_command_t(target_c, 0xEE, 0xD1, resp);
    if (target_c->pending_card_trade) {
      send_command_t(c, 0xEE, 0xD1, resp);
    }

  } else if (msg.flag == 0xD2) {
    check_size_v(msg.data.size(), 0);

    if (!c->pending_card_trade) {
      throw std::runtime_error("player executed a card trade with none pending");
    }

    auto target_c = l->clients.at(c->pending_card_trade->other_client_id);
    if (!target_c) {
      throw std::runtime_error("card trade target player is missing");
    }
    if (!target_c->pending_card_trade) {
      throw std::runtime_error("player executed a card trade with no other side pending");
    }
    if (target_c->pending_card_trade->other_client_id != c->lobby_client_id) {
      throw std::runtime_error("player executed an asymmetric card trade");
    }

    c->pending_card_trade->confirmed = true;
    if (target_c->pending_card_trade->confirmed) {
      send_execute_card_trade(c, target_c->pending_card_trade->card_to_count);
      send_execute_card_trade(target_c, c->pending_card_trade->card_to_count);
      S_CardTradeComplete_Ep3_EE_FlagD4 resp = {1};
      send_command_t(c, 0xEE, 0xD4, resp);
      send_command_t(target_c, 0xEE, 0xD4, resp);
      c->pending_card_trade.reset();
      target_c->pending_card_trade.reset();
    }

  } else if (msg.flag == 0xD4) {
    check_size_v(msg.data.size(), 0);

    // See the D4 handler for why this check exists (and why it doesn't throw)
    if (!c->pending_card_trade) {
      return;
    }
    uint8_t other_client_id = c->pending_card_trade->other_client_id;
    c->pending_card_trade.reset();
    S_CardTradeComplete_Ep3_EE_FlagD4 resp = {0};
    send_command_t(c, 0xEE, 0xD4, resp);

    // Cancel the other side of the trade too, if it's open
    auto target_c = l->clients.at(other_client_id);
    if (!target_c ||
        !target_c->pending_card_trade ||
        (target_c->pending_card_trade->other_client_id != c->lobby_client_id)) {
      return;
    }
    target_c->pending_card_trade.reset();
    send_command_t(target_c, 0xEE, 0xD4, resp);

  } else {
    throw std::runtime_error("invalid card trade operation");
  }
}

static void on_EF_Ep3(std::shared_ptr<Client> c, Channel::Message& msg) {
  check_size_v(msg.data.size(), 0);
  if (!is_ep3(c->version())) {
    throw std::runtime_error("non-Ep3 client sent card auction request");
  }
  auto l = c->require_lobby();
  if (!l->is_game() || !l->is_ep3()) {
    throw std::runtime_error("client sent card auction request outside of Ep3 game");
  }
  send_ep3_card_auction(l);
}

static void on_EA_BB(std::shared_ptr<Client> c, Channel::Message& msg) {
  switch (msg.command) {
    case 0x01EA: { // Create team
      const auto& cmd = check_size_t<C_CreateTeam_BB_01EA>(msg.data);
      std::string team_name = cmd.name.decode(c->language());
      if (c->s->team_index->get_by_name(team_name)) {
        send_command(c, 0x02EA, 0x00000002);
      } else if (c->login->account->bb_team_id != 0) {
        // TODO: What's the right error code to use here?
        send_command(c, 0x02EA, 0x00000001);
      } else {
        std::string player_name = c->character_file()->disp.visual.name.decode(c->language());
        auto team = c->s->team_index->create(team_name, c->login->account->account_id, player_name);
        c->login->account->bb_team_id = team->team_id;
        c->login->account->save();

        send_command(c, 0x02EA, 0x00000000);
        send_team_metadata_change_notifications(
            c->s, team, c->login->account->account_id, TeamMetadataChange::TEAM_CREATED);
      }
      break;
    }

    case 0x03EA: { // Add team member
      auto team = c->team();
      if (team && team->members.at(c->login->account->account_id).privilege_level() >= 0x30) {
        const auto& cmd = check_size_t<C_AddOrRemoveTeamMember_BB_03EA_05EA>(msg.data);

        std::shared_ptr<Client> added_c;
        try {
          added_c = c->s->find_client(nullptr, cmd.guild_card_number);
        } catch (const std::out_of_range&) {
          send_command(c, 0x04EA, 0x00000006);
        }

        if (added_c && added_c->login) {
          auto added_c_team = added_c->team();
          if (added_c_team) {
            send_command(c, 0x04EA, 0x00000001);
            send_command(added_c, 0x04EA, 0x00000001);

          } else if (!team->can_add_member()) {
            // Send "team is full" error
            send_command(c, 0x04EA, 0x00000005);
            send_command(added_c, 0x04EA, 0x00000005);

          } else {
            added_c->login->account->bb_team_id = team->team_id;
            added_c->login->account->save();
            c->s->team_index->add_member(
                team->team_id,
                added_c->login->account->account_id,
                added_c->character_file()->disp.visual.name.decode(added_c->language()));
            send_command(c, 0x04EA, 0x00000000);
            send_command(added_c, 0x04EA, 0x00000000);
            send_team_metadata_change_notifications(
                c->s, team, added_c->login->account->account_id, TeamMetadataChange::TEAM_MEMBER_COUNT);
          }
        }
      }
      break;
    }

    case 0x05EA: { // Remove team member
      auto team = c->team();
      if (team) {
        const auto& cmd = check_size_t<C_AddOrRemoveTeamMember_BB_03EA_05EA>(msg.data);
        bool is_removing_self = (cmd.guild_card_number == c->login->account->account_id);
        if (is_removing_self ||
            (team->members.at(c->login->account->account_id).privilege_level() >= 0x30)) {
          if (c->s->team_index->remove_member(team->team_id, cmd.guild_card_number)) {
            auto ev_source = c->ev_source();
            ev_source.team_id = team->team_id;
            c->s->events.on_disband_team(ev_source);
          }
          auto removed_account = c->s->account_index->from_account_id(cmd.guild_card_number);
          removed_account->bb_team_id = 0;
          removed_account->save();
          send_command(c, 0x06EA, 0x00000000);

          std::shared_ptr<Client> removed_c;
          if (is_removing_self) {
            removed_c = c;
          } else {
            try {
              removed_c = c->s->find_client(nullptr, cmd.guild_card_number);
            } catch (const std::out_of_range&) {
            }
          }
          uint32_t removed_account_id = (removed_c && removed_c->login) ? removed_c->login->account->account_id : 0;
          send_team_metadata_change_notifications(
              c->s, team, removed_account_id, TeamMetadataChange::TEAM_MEMBER_COUNT);
        } else {
          // TODO: Figure out the right error code to use here.
          send_command(c, 0x06EA, 0x00000001);
        }
      }
      break;
    }

    case 0x07EA: { // Team chat
      auto team = c->team();
      if (team) {
        check_size_v(msg.data.size(), sizeof(SC_TeamChat_BB_07EA) + 4, 0xFFFF);
        static const std::string required_end("\0\0", 2);
        if (msg.data.ends_with(required_end)) {
          for (const auto& it : team->members) {
            try {
              auto target_c = c->s->find_client(nullptr, it.second.account_id);
              send_command(target_c, 0x07EA, 0x00000000, msg.data);
            } catch (const std::out_of_range&) {
            }
          }
        }
      }
      break;
    }

    case 0x08EA: // Get team member list
      send_team_member_list(c);
      break;

    case 0x0DEA: { // Get team name
      auto team = c->team();
      if (team) {
        S_TeamName_BB_0EEA cmd;
        cmd.team_name.encode(team->name, c->language());
        send_command_t(c, 0x0EEA, 0x00000000, cmd);
      } else {
        throw std::runtime_error("client is not in a team");
      }
      break;
    }

    case 0x0FEA: { // Set team flag
      auto team = c->team();
      if (team && team->members.at(c->login->account->account_id).check_flag(TeamIndex::Team::Member::Flag::IS_MASTER)) {
        const auto& cmd = check_size_t<C_SetTeamFlag_BB_0FEA>(msg.data);
        c->s->team_index->set_flag_data(team->team_id, cmd.flag_data);
        send_team_metadata_change_notifications(c->s, team, 0, TeamMetadataChange::FLAG_DATA);
      }
      break;
    }

    case 0x10EA: { // Disband team
      auto team = c->team();
      if (team && team->members.at(c->login->account->account_id).check_flag(TeamIndex::Team::Member::Flag::IS_MASTER)) {
        auto ev_source = c->ev_source();
        c->s->team_index->disband(team->team_id);
        c->s->events.on_disband_team(ev_source);
        send_command(c, 0x10EA, 0x00000000);
        send_team_metadata_change_notifications(c->s, team, 0, TeamMetadataChange::TEAM_DISBANDED);
      }
      break;
    }

    case 0x11EA: { // Change member privilege level
      auto team = c->team();
      if (team) {
        auto& cmd = check_size_t<C_ChangeTeamMemberPrivilegeLevel_BB_11EA>(msg.data);
        if (cmd.guild_card_number == c->login->account->account_id) {
          throw std::runtime_error("this command cannot be used to modify your own permissions");
        }

        // The client only sends this command with flag = 0x00, 0x30, or 0x40
        switch (msg.flag) {
          case 0x00: // Demote member
            if (c->s->team_index->demote_leader(c->login->account->account_id, cmd.guild_card_number)) {
              send_command(c, 0x11EA, 0x00000000);
              send_team_metadata_change_notifications(c->s, team, cmd.guild_card_number, 0);
            } else {
              send_command(c, 0x11EA, 0x00000005);
            }
            break;
          case 0x30: // Promote member
            if (c->s->team_index->promote_leader(c->login->account->account_id, cmd.guild_card_number)) {
              send_command(c, 0x11EA, 0x00000000);
              send_team_metadata_change_notifications(c->s, team, cmd.guild_card_number, 0);
            } else {
              send_command(c, 0x11EA, 0x00000005);
            }
            break;
          case 0x40: // Transfer master
            c->s->team_index->change_master(c->login->account->account_id, cmd.guild_card_number);
            send_command(c, 0x11EA, 0x00000000);
            send_team_metadata_change_notifications(
                c->s, team, cmd.guild_card_number, TeamMetadataChange::TEAM_MASTER);
            break;
          default:
            throw std::runtime_error("invalid privilege level");
        }
      }
      break;
    }

    case 0x13EA: // List player memberships for invitation menu
      send_all_nearby_team_metadatas_to_client(c, true);
      break;

    case 0x14EA: // List player memberships for lobby metadata
      send_all_nearby_team_metadatas_to_client(c, false);
      break;

    case 0x18EA: // Ranking information
      send_intra_team_ranking(c);
      break;

    case 0x19EA: // List purchased team rewards
    case 0x1AEA: // List team rewards available for purchase
      send_team_reward_list(c, (msg.command == 0x19EA));
      break;

    case 0x1BEA: // Buy generic team reward
    case 0x1EEA: // Buy rename-team reward
    case 0x20EA: { // Buy bank item team reward
      uint32_t error_code = 0xFFFFFFFF;
      auto team = c->team();
      if (team) {
        std::string new_team_name;
        if (msg.command == 0x1EEA) {
          const auto& cmd = check_size_t<C_RenameTeam_BB_1EEA>(msg.data);
          new_team_name = cmd.new_team_name.decode(c->language());
        } else {
          check_size_v(msg.data.size(), 0); // No data should be sent in 1BEA or 20EA
        }

        const auto& reward = c->s->team_index->get_reward_def(msg.flag);

        for (const auto& key : reward.prerequisite_keys) {
          if (!team->has_reward(key)) {
            throw std::runtime_error("Not all prerequisite rewards have been purchased");
          }
        }
        if (reward.is_unique && team->has_reward(reward.key)) {
          throw std::runtime_error("Team reward already purchased");
        }
        if (!c->s->team_index->can_buy_reward(team->team_id, reward)) {
          throw std::runtime_error("Not enough team points available");
        }

        if (!reward.reward_item.empty()) {
          auto bank = c->bank_file();
          if (bank->can_add_item()) {
            bank->add_item(reward.reward_item, *c->s->data->item_stack_limits(c->version()));
            c->print_bank();
            error_code = 0; // Bank item created
          } else {
            error_code = 7; // Bank is full
          }
        } else if (!new_team_name.empty()) {
          if (c->s->team_index->get_by_name(new_team_name)) {
            error_code = 2; // Team name already in use
          } else {
            c->s->team_index->rename(team->team_id, new_team_name);
            send_team_metadata_change_notifications(c->s, team, 0, TeamMetadataChange::TEAM_NAME);
            error_code = 0; // Team name changed
          }
        } else {
          error_code = 0; // No error
        }

        if (error_code == 0) {
          c->s->team_index->buy_reward(team->team_id, reward);
          if (reward.reward_flag != TeamIndex::Team::RewardFlag::NONE) {
            send_team_metadata_change_notifications(c->s, team, 0, TeamMetadataChange::REWARD_FLAGS);
          }
        }
      } else {
        error_code = 1; // Not in a team (TODO: What's the right error code for this?)
      }

      if (msg.command == 0x1EEA) {
        send_command(c, 0x1FEA, error_code);
      } else if (msg.command == 0x20EA) {
        send_command(c, 0x20EA, error_code);
      }
      break;
    }

    case 0x1CEA:
      send_cross_team_ranking(c);
      break;

    default:
      throw std::runtime_error("invalid team command");
  }
}

static void on_ignored(std::shared_ptr<Client>, Channel::Message&) {}

static void on_invalid(std::shared_ptr<Client> c, Channel::Message& msg) {
  c->log.warning_f("Unknown command: size={:04X} command={:04X} flag={:08X}", msg.data.size(), msg.command, msg.flag);
  throw std::invalid_argument("unimplemented command");
}

using CommandHandlerFn = void (*)(std::shared_ptr<Client> c, Channel::Message& msg);
using CommandHandlerCoro = asio::awaitable<void> (*)(std::shared_ptr<Client> c, Channel::Message& msg);
using CommandHandler = std::variant<CommandHandlerFn, CommandHandlerCoro>;

// Command handler table, indexed by command number and game version. Null entries in this table cause
// on_unimplemented_command to be called, which disconnects the client.
static_assert(NUM_VERSIONS == 14, "Don\'t forget to update the ReceiveCommands handler table");
static CommandHandler handlers[0x100][NUM_VERSIONS] = {
    // clang-format off
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* 00 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 01 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 02 */ {on_02_U,    on_02_U,    on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 03 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 04 */ {on_04_U,    on_04_U,    on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 05 */ {on_invalid, on_invalid, on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_05_XB,       on_ignored},
/* 06 */ {on_invalid, on_invalid, on_06,          on_06,          on_06,          on_06,          on_06,          on_06,          on_06,          on_06,          on_06,          on_06,          on_06,          on_06},
/* 07 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 08 */ {on_invalid, on_invalid, on_08_E6,       on_08_E6,       on_08_E6,       on_08_E6,       on_08_E6,       on_08_E6,       on_08_E6,       on_08_E6,       on_08_E6,       on_08_E6,       on_08_E6,       on_08_E6},
/* 09 */ {on_invalid, on_invalid, on_09,          on_09,          on_09,          on_09,          on_09,          on_09,          on_09,          on_09,          on_09,          on_09,          on_09,          on_09},
/* 0A */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 0B */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 0C */ {on_invalid, on_invalid, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 0D */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 0E */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 0F */ {on_0F_U,    on_0F_U,    on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* 10 */ {on_10_U,    on_10_U,    on_10<false>,   on_10<false>,   on_10<false>,   on_10<false>,   on_10<true>,    on_10<true>,    on_10<false>,   on_10<false>,   on_10<false>,   on_10<false>,   on_10<false>,   on_10<true>},
/* 11 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 12 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 13 */ {on_invalid, on_invalid, on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_13_A7_V3_V4, on_13_A7_V3_V4, on_13_A7_V3_V4, on_13_A7_V3_V4, on_13_A7_V3_V4, on_13_A7_V3_V4},
/* 14 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 15 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 16 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 17 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 18 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 19 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 1A */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 1B */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 1C */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 1D */ {on_invalid, on_invalid, on_1D,          on_1D,          on_1D,          on_1D,          on_1D,          on_1D,          on_1D,          on_1D,          on_1D,          on_1D,          on_1D,          on_1D},
/* 1E */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 1F */ {on_invalid, on_invalid, on_1F,          on_1F,          on_1F,          on_1F,          on_1F,          on_1F,          on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* 20 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 21 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 22 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_ignored},
/* 23 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 24 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 25 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 26 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 27 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 28 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 29 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 2A */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 2B */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 2C */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 2D */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 2E */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 2F */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* 30 */ {on_invalid, on_invalid, on_30,          on_30,          on_30,          on_30,          on_30,          on_30,          on_30,          on_30,          on_30,          on_30,          on_30,          on_30},
/* 31 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 32 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 33 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 34 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 35 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 36 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 37 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 38 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 39 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 3A */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 3B */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 3C */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 3D */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 3E */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 3F */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* 40 */ {on_invalid, on_invalid, on_40,          on_40,          on_40,          on_40,          on_40,          on_40,          on_40,          on_40,          on_40,          on_40,          on_40,          on_40},
/* 41 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 42 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 43 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 44 */ {on_invalid, on_invalid, on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored},
/* 45 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 46 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 47 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 48 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 49 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 4A */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 4B */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 4C */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 4D */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 4E */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 4F */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* 50 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 51 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 52 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 53 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 54 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 55 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 56 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 57 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 58 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 59 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 5A */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 5B */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 5C */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 5D */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 5E */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 5F */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* 60 */ {on_invalid, on_invalid, on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB},
/* 61 */ {on_invalid, on_invalid, on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98},
/* 62 */ {on_invalid, on_invalid, on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB},
/* 63 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 64 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 65 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 66 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 67 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 68 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 69 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 6A */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 6B */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 6C */ {on_invalid, on_invalid, on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB},
/* 6D */ {on_invalid, on_invalid, on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB,    on_6x_C9_CB},
/* 6E */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 6F */ {on_invalid, on_invalid, on_6F,          on_6F,          on_6F,          on_6F,          on_6F,          on_6F,          on_6F,          on_6F,          on_6F,          on_6F,          on_6F,          on_6F},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* 70 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 71 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 72 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 73 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 74 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 75 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 76 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 77 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 78 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 79 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 7A */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 7B */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 7C */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 7D */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 7E */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 7F */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* 80 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 81 */ {on_invalid, on_invalid, on_81,          on_81,          on_81,          on_81,          on_81,          on_81,          on_81,          on_81,          on_81,          on_81,          on_81,          on_81},
/* 82 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 83 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 84 */ {on_invalid, on_invalid, on_84,          on_84,          on_84,          on_84,          on_84,          on_84,          on_84,          on_84,          on_84,          on_84,          on_84,          on_84},
/* 85 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 86 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 87 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 88 */ {on_invalid, on_invalid, on_88_DCNTE,    on_88_DCNTE,    on_88_DCNTE,    on_88_DCNTE,    on_invalid,     on_invalid,     on_88_DCNTE,    on_88_DCNTE,    on_88_DCNTE,    on_88_DCNTE,    on_invalid,     on_invalid},
/* 89 */ {on_invalid, on_invalid, on_89,          on_89,          on_89,          on_89,          on_89,          on_89,          on_89,          on_89,          on_89,          on_89,          on_89,          on_89},
/* 8A */ {on_invalid, on_invalid, on_8A,          on_8A,          on_8A,          on_8A,          on_8A,          on_8A,          on_8A,          on_8A,          on_8A,          on_8A,          on_8A,          on_8A},
/* 8B */ {on_invalid, on_invalid, on_8B_DCNTE,    on_8B_DCNTE,    on_8B_DCNTE,    on_8B_DCNTE,    on_invalid,     on_invalid,     on_8B_DCNTE,    on_8B_DCNTE,    on_8B_DCNTE,    on_8B_DCNTE,    on_invalid,     on_invalid},
/* 8C */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 8D */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 8E */ {on_invalid, on_invalid, on_8E_DCNTE,    on_8E_DCNTE,    on_8E_DCNTE,    on_8E_DCNTE,    on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 8F */ {on_invalid, on_invalid, on_8F_DCNTE,    on_8F_DCNTE,    on_8F_DCNTE,    on_8F_DCNTE,    on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* 90 */ {on_invalid, on_invalid, on_90_DC,       on_90_DC,       on_90_DC,       on_90_DC,       on_invalid,     on_invalid,     on_90_DC,       on_90_DC,       on_90_DC,       on_90_DC,       on_invalid,     on_invalid},
/* 91 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 92 */ {on_invalid, on_invalid, on_92_DC,       on_92_DC,       on_92_DC,       on_92_DC,       on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 93 */ {on_invalid, on_invalid, on_93_DC,       on_93_DC,       on_93_DC,       on_93_DC,       on_invalid,     on_invalid,     on_93_DC,       on_93_DC,       on_93_DC,       on_93_DC,       on_invalid,     on_93_BB},
/* 94 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 95 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 96 */ {on_invalid, on_invalid, on_96,          on_96,          on_96,          on_96,          on_96,          on_96,          on_96,          on_96,          on_96,          on_96,          on_96,          on_invalid},
/* 97 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 98 */ {on_invalid, on_invalid, on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98,       on_61_98},
/* 99 */ {on_invalid, on_invalid, on_99,          on_99,          on_99,          on_99,          on_99,          on_99,          on_99,          on_99,          on_99,          on_99,          on_99,          on_99},
/* 9A */ {on_invalid, on_invalid, on_9A,          on_9A,          on_9A,          on_9A,          on_9A,          on_9A,          on_9A,          on_9A,          on_9A,          on_9A,          on_invalid,     on_invalid},
/* 9B */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* 9C */ {on_invalid, on_invalid, on_9C,          on_9C,          on_9C,          on_9C,          on_9C,          on_9C,          on_9C,          on_9C,          on_9C,          on_9C,          on_9C,          on_invalid},
/* 9D */ {on_invalid, on_invalid, on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9D_9E,       on_invalid},
/* 9E */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9D_9E,       on_9E_XB,       on_invalid},
/* 9F */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* A0 */ {on_invalid, on_invalid, on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1},
/* A1 */ {on_invalid, on_invalid, on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1,       on_A0_A1},
/* A2 */ {on_invalid, on_invalid, on_A2,          on_A2,          on_A2,          on_A2,          on_A2,          on_A2,          on_A2,          on_A2,          on_A2,          on_A2,          on_A2,          on_A2},
/* A3 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* A4 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* A5 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* A6 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored,     on_ignored},
/* A7 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_13_A7_V3_V4, on_13_A7_V3_V4, on_13_A7_V3_V4, on_13_A7_V3_V4, on_13_A7_V3_V4, on_13_A7_V3_V4},
/* A8 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* A9 */ {on_invalid, on_invalid, on_A9,          on_A9,          on_A9,          on_A9,          on_A9,          on_A9,          on_A9,          on_A9,          on_A9,          on_A9,          on_A9,          on_A9},
/* AA */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_AA,          on_AA,          on_AA,          on_AA,          on_AA,          on_AA,          on_AA,          on_AA},
/* AB */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* AC */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_AC_V3_BB,    on_AC_V3_BB,    on_AC_V3_BB,    on_AC_V3_BB,    on_AC_V3_BB,    on_AC_V3_BB},
/* AD */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* AE */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* AF */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* B0 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* B1 */ {on_invalid, on_invalid, on_B1,          on_B1,          on_B1,          on_B1,          on_B1,          on_B1,          on_B1,          on_B1,          on_B1,          on_B1,          on_B1,          on_invalid},
/* B2 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* B3 */ {on_invalid, on_invalid, on_B3,          on_B3,          on_B3,          on_B3,          on_B3,          on_B3,          on_B3,          on_B3,          on_B3,          on_B3,          on_B3,          on_B3},
/* B4 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* B5 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* B6 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* B7 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_B7_Ep3,      on_B7_Ep3,      on_invalid,     on_invalid},
/* B8 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_ignored,     on_ignored,     on_invalid,     on_invalid},
/* B9 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_ignored,     on_ignored,     on_invalid,     on_invalid},
/* BA */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_BA_Ep3,      on_BA_Ep3,      on_invalid,     on_invalid},
/* BB */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* BC */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* BD */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* BE */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* BF */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* C0 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_C0,          on_C0,          on_C0,          on_C0,          on_C0,          on_C0,          on_C0,          on_C0,          on_C0},
/* C1 */ {on_invalid, on_invalid, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_0C_C1_E7_EC},
/* C2 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_C2,          on_C2,          on_C2,          on_C2,          on_C2,          on_C2,          on_C2,          on_C2,          on_C2},
/* C3 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_C3,          on_C3,          on_C3,          on_C3,          on_C3,          on_C3,          on_C3,          on_C3,          on_C3},
/* C4 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* C5 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* C6 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_C6,          on_C6,          on_C6,          on_C6,          on_C6,          on_C6,          on_C6,          on_C6},
/* C7 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_C7,          on_C7,          on_C7,          on_C7,          on_C7,          on_C7,          on_C7,          on_C7},
/* C8 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_C8,          on_C8,          on_C8,          on_C8,          on_C8,          on_C8,          on_C8,          on_C8},
/* C9 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_6x_C9_CB,    on_6x_C9_CB,    on_C9_XB,       on_invalid},
/* CA */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_CA_Ep3,      on_CA_Ep3,      on_invalid,     on_invalid},
/* CB */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_6x_C9_CB,    on_6x_C9_CB,    on_invalid,     on_invalid},
/* CC */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* CD */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* CE */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* CF */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* D0 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_D0_V3_BB,    on_D0_V3_BB,    on_D0_V3_BB,    on_D0_V3_BB,    on_D0_V3_BB,    on_D0_V3_BB},
/* D1 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* D2 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_D2_V3_BB,    on_D2_V3_BB,    on_D2_V3_BB,    on_D2_V3_BB,    on_D2_V3_BB,    on_D2_V3_BB},
/* D3 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* D4 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_D4_V3_BB,    on_D4_V3_BB,    on_D4_V3_BB,    on_D4_V3_BB,    on_D4_V3_BB,    on_D4_V3_BB},
/* D5 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* D6 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_D6_V3,       on_D6_V3,       on_D6_V3,       on_D6_V3,       on_D6_V3,       on_invalid},
/* D7 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_D7_GC,       on_D7_GC,       on_D7_GC,       on_D7_GC,       on_D7_GC,       on_invalid},
/* D8 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_D8,          on_D8,          on_D8,          on_D8,          on_D8,          on_D8,          on_D8,          on_D8},
/* D9 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_D9,          on_D9,          on_D9,          on_D9,          on_D9,          on_D9,          on_D9,          on_D9},
/* DA */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* DB */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_DB_GC,       on_DB_GC,       on_DB_GC,       on_DB_GC,       on_DB_XB,       on_invalid},
/* DC */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_DC_Ep3,      on_DC_Ep3,      on_invalid,     on_DC_BB},
/* DD */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* DE */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* DF */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_DF_BB},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* E0 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_E0_BB},
/* E1 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* E2 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_E2_Ep3,      on_E2_Ep3,      on_invalid,     on_E2_BB},
/* E3 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_E3_BB},
/* E4 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_E4_Ep3,      on_E4_Ep3,      on_invalid,     on_invalid},
/* E5 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_E5_Ep3,      on_E5_Ep3,      on_invalid,     on_E5_BB},
/* E6 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_08_E6,       on_08_E6,       on_invalid,     on_invalid},
/* E7 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_invalid,     on_E7_BB},
/* E8 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_E8_BB},
/* E9 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* EA */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_EA_BB},
/* EB */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_EB_BB},
/* EC */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_0C_C1_E7_EC, on_0C_C1_E7_EC, on_invalid,     on_EC_BB},
/* ED */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_ED_BB},
/* EE */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_EE_Ep3,      on_EE_Ep3,      on_invalid,     on_invalid},
/* EF */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_EF_Ep3,      on_EF_Ep3,      on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
/* F0 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* F1 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* F2 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* F3 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* F4 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* F5 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* F6 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* F7 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* F8 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* F9 */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* FA */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* FB */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* FC */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* FD */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* FE */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
/* FF */ {on_invalid, on_invalid, on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid,     on_invalid},
//        PC_PATCH    BB_PATCH    DC_NTE          DC_11_2000      DC_V1           DC_V2           PC_NTE          PC_V2           GC_NTE          GC_V3           GC_EP3_NTE      GC_EP3          XB_V3           BB_V4
    // clang-format on
};

static void check_logged_out_command(Version version, uint8_t command) {
  switch (version) {
    case Version::PC_PATCH:
    case Version::BB_PATCH:
      break;
    case Version::DC_NTE:
    case Version::DC_11_2000:
    case Version::DC_V1:
    case Version::DC_V2:
      // newserv doesn't actually know that DC clients are DC until it receives an appropriate login command (93, 9A,
      // or 9D), but those commands also log the client in, so this case should never be executed.
      throw std::logic_error("cannot check logged-out command for DC client");
    case Version::PC_NTE:
    case Version::PC_V2:
      if (command != 0x9A && command != 0x9C && command != 0x9D) {
        throw std::runtime_error("only commands 9A, 9C, and 9D may be sent before login");
      }
      break;
    case Version::GC_NTE:
    case Version::GC_V3:
    case Version::GC_EP3_NTE:
    case Version::GC_EP3:
      // See comment in the DC case above for why DC commands are included here.
      if ((command != 0x88) && // DC NTE
          (command != 0x8B) && // DC NTE
          (command != 0x90) && // DC v1
          (command != 0x93) && // DC v1
          (command != 0x9A) && // DC v2
          (command != 0x9C) && // DC v2, GC
          (command != 0x9D) && // DC v2, GC trial edition
          (command != 0x9E) && // GC non-trial
          (command != 0xDB)) { // GC non-trial
        throw std::runtime_error("only commands 88, 8B, 90, 93, 9A, 9C, 9D, 9E, and DB may be sent before login");
      }
      break;
    case Version::XB_V3:
      if ((command != 0x9E) && (command != 0x9F) && (command != 0xDB)) {
        throw std::runtime_error("only commands 9E and 9F may be sent before login");
      }
      break;
    case Version::BB_V4:
      if (command != 0x93) {
        throw std::runtime_error("only command 93 may be sent before login");
      }
      break;
    default:
      throw std::logic_error("invalid game version");
  }
}

static void check_data_server_command(uint16_t command, bool is_data_server_phase) {
  bool is_data_server_command;
  uint8_t main_command = command & 0xFF;
  if (main_command < 0xC0) {
    is_data_server_command = false;
  } else if (main_command == 0xE8) {
    // Special case: some of these are data server commands, some aren't
    is_data_server_command = (command <= 0x03E8);
  } else {
    //                          CCCCCCCCCCCCCCCCDDDDDDDDDDDDDDDDEEEEEEEEEEEEEEEEFFFFFFFFFFFFFFFF
    //                          0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF
    constexpr uint64_t mask = 0b0000000000000000000000000000100010110100100110000000000000000000;
    is_data_server_command = (mask & (1ULL << (0xFF - main_command)));
  }

  if (is_data_server_command && !is_data_server_phase) {
    throw std::runtime_error("Command is only valid during the data server phase");
  } else if (!is_data_server_command && is_data_server_phase) {
    throw std::runtime_error("Command is not valid during the data server phase");
  }
}

asio::awaitable<void> on_command(std::shared_ptr<Client> c, std::unique_ptr<Channel::Message> msg) {
  c->reschedule_ping_and_timeout_timers();

  // Most of the command handlers assume the client is registered, logged in, and not banned (and therefore that
  // c->login is not null), so the client is allowed to access normal functionality. This check prevents clients from
  // sneakily sending commands to access functionality without logging in.
  if (!c->login) {
    check_logged_out_command(c->version(), msg->command);
  }
  if (is_v4(c->version())) {
    check_data_server_command(msg->command, c->is_data_server_phase());
  }

  if (c->proxy_session) {
    co_await on_proxy_command(c, false, std::move(msg));
  } else {
    const auto& fn = handlers[msg->command & 0xFF][static_cast<size_t>(c->version())];
    if (std::holds_alternative<CommandHandlerFn>(fn)) {
      std::get<CommandHandlerFn>(fn)(c, *msg);
    } else {
      co_await std::get<CommandHandlerCoro>(fn)(c, *msg);
    }
  }
}

asio::awaitable<void> on_command_with_header(std::shared_ptr<Client> c, const std::string& data) {
  switch (c->version()) {
    case Version::DC_NTE:
    case Version::DC_11_2000:
    case Version::DC_V1:
    case Version::DC_V2:
    case Version::GC_NTE:
    case Version::GC_V3:
    case Version::GC_EP3_NTE:
    case Version::GC_EP3:
    case Version::XB_V3: {
      auto& header = check_size_t<PSOCommandHeaderDCV3>(data, 0xFFFF);
      auto msg = std::make_unique<Channel::Message>(Channel::Message{
          .command = header.command, .flag = header.flag, .data = data.substr(sizeof(header))});
      co_await on_command(c, std::move(msg));
      break;
    }
    case Version::PC_NTE:
    case Version::PC_V2: {
      auto& header = check_size_t<PSOCommandHeaderPC>(data, 0xFFFF);
      auto msg = std::make_unique<Channel::Message>(Channel::Message{
          .command = header.command, .flag = header.flag, .data = data.substr(sizeof(header))});
      co_await on_command(c, std::move(msg));
      break;
    }
    case Version::BB_V4: {
      auto& header = check_size_t<PSOCommandHeaderBB>(data, 0xFFFF);
      auto msg = std::make_unique<Channel::Message>(Channel::Message{
          .command = header.command, .flag = header.flag, .data = data.substr(sizeof(header))});
      co_await on_command(c, std::move(msg));
      break;
    }
    default:
      throw std::logic_error("unimplemented game version in on_command_with_header");
  }
}
