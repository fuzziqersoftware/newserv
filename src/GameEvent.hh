#pragma once

#include <phosg/Types.hh>
#include <string>

enum class GameEventType {
  PLAYER_LOGIN = 0,
  PLAYER_LOGOUT,
  CREATE_LOBBY,
  DESTROY_LOBBY,
  PLAYER_JOIN_LOBBY,
  PLAYER_LEAVE_LOBBY,
  SET_LOBBY_QUEST,
  BATTLE_COMPLETED,
  CHALLENGE_COMPLETED,
  ENEMY_KILL,
  RARE_DROP,
  BATTLE_RESULT,
  CHALLENGE_TIME,
  CHALLENGE_RANK,
  CHALLENGE_PRIZE,
  // TODO: Add more event types as needed
  NUM_EVENT_TYPES,
};

template <>
GameEventType phosg::enum_for_name<GameEventType>(const std::string& name);
template <>
const char* phosg::name_for_enum<GameEventType>(GameEventType type);
