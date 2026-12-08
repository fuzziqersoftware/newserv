#include "GameEvent.hh"

#include <phosg/Strings.hh>

template <>
GameEventType phosg::enum_for_name<GameEventType>(const std::string& name) {
  std::string upper_name = phosg::toupper(name);
  if (upper_name == "PLAYER_LOGIN") {
    return GameEventType::PLAYER_LOGIN;
  } else if (upper_name == "PLAYER_LOGOUT") {
    return GameEventType::PLAYER_LOGOUT;
  } else if (upper_name == "CREATE_LOBBY") {
    return GameEventType::CREATE_LOBBY;
  } else if (upper_name == "DESTROY_LOBBY") {
    return GameEventType::DESTROY_LOBBY;
  } else if (upper_name == "PLAYER_JOIN_LOBBY") {
    return GameEventType::PLAYER_JOIN_LOBBY;
  } else if (upper_name == "PLAYER_LEAVE_LOBBY") {
    return GameEventType::PLAYER_LEAVE_LOBBY;
  } else if (upper_name == "SET_LOBBY_QUEST") {
    return GameEventType::SET_LOBBY_QUEST;
  } else if (upper_name == "BATTLE_COMPLETED") {
    return GameEventType::BATTLE_COMPLETED;
  } else if (upper_name == "CHALLENGE_COMPLETED") {
    return GameEventType::CHALLENGE_COMPLETED;
  } else if (upper_name == "ENEMY_KILL") {
    return GameEventType::ENEMY_KILL;
  } else if (upper_name == "RARE_DROP") {
    return GameEventType::RARE_DROP;
  } else if (upper_name == "BATTLE_RESULT") {
    return GameEventType::BATTLE_RESULT;
  } else if (upper_name == "CHALLENGE_TIME") {
    return GameEventType::CHALLENGE_TIME;
  } else if (upper_name == "CHALLENGE_RANK") {
    return GameEventType::CHALLENGE_RANK;
  } else if (upper_name == "CHALLENGE_PRIZE") {
    return GameEventType::CHALLENGE_PRIZE;
  } else {
    throw std::runtime_error("Invalid event type");
  }
}

template <>
const char* phosg::name_for_enum<GameEventType>(GameEventType type) {
  switch (type) {
    case GameEventType::PLAYER_LOGIN:
      return "PLAYER_LOGIN";
    case GameEventType::PLAYER_LOGOUT:
      return "PLAYER_LOGOUT";
    case GameEventType::CREATE_LOBBY:
      return "CREATE_LOBBY";
    case GameEventType::DESTROY_LOBBY:
      return "DESTROY_LOBBY";
    case GameEventType::PLAYER_JOIN_LOBBY:
      return "PLAYER_JOIN_LOBBY";
    case GameEventType::PLAYER_LEAVE_LOBBY:
      return "PLAYER_LEAVE_LOBBY";
    case GameEventType::SET_LOBBY_QUEST:
      return "SET_LOBBY_QUEST";
    case GameEventType::BATTLE_COMPLETED:
      return "BATTLE_COMPLETED";
    case GameEventType::CHALLENGE_COMPLETED:
      return "CHALLENGE_COMPLETED";
    case GameEventType::ENEMY_KILL:
      return "ENEMY_KILL";
    case GameEventType::RARE_DROP:
      return "RARE_DROP";
    case GameEventType::BATTLE_RESULT:
      return "BATTLE_RESULT";
    case GameEventType::CHALLENGE_TIME:
      return "CHALLENGE_TIME";
    case GameEventType::CHALLENGE_RANK:
      return "CHALLENGE_RANK";
    case GameEventType::CHALLENGE_PRIZE:
      return "CHALLENGE_PRIZE";
    default:
      throw std::runtime_error("Invalid event type");
  }
}
