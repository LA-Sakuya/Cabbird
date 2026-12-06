
-- Azur collection targets: Kibo movement.cpp RefreshMap() + CollectNext() as a Lua chunk.
-- TDWorldmap rows are IL2CPP value types; reading them through xLua (as exploration.lua does)
-- avoids invoking value-type methods from native code. Kibo groups: 1 chests, 2 puzzles and
-- oculi, 3 collectibles, 4 kibo eggs, 5 enemies, 6 teleport points, 7 other points.
local S = rawget(_G, "__azur_collect")
if type(S) ~= "table" or S.ver ~= 1 then
  S = {ver = 1, visited = {}}
  rawset(_G, "__azur_collect", S)
end
S.visited = S.visited or {}

S.spots = S.spots or {}
-- Collection ids of egg candidate positions: offset reborn position ids clear of map object ids.
local EGG_POINT_BASE = 900000000

local worldEggs    -- live KiboEgg entities, defined below
local worldChests  -- live chest entities (run-time spawned chests), defined below
local CHEST_TYPES = {"Chest", "ChestWooden", "ChestSilver", "ChestIron", "ChestGold", "PuzzleChestItem", "ChestEnemies"}
local dynamicEggs  -- whole-map run-time KiboEgg objects, defined below
local remoteEggs   -- this cycle's KiboEgg objects from the server's remote dynamic query, defined below

local TYPES = {
  {"ChestGold",1},{"ChestSilver",1},{"ChestIron",1},{"ChestWooden",1},{"Chest",1},
  {"PuzzleChestItem",1},{"ChestEnemies",1},{"Oculus",2},{"Wumi",2},{"GuideNavigator",2},
  {"PuzzleItem",2},{"RepairItem",2},{"PetPuzzleAttrItem",2},{"PetPuzzleTalkItem",2},{"Playable",2},
  {"Item",3},{"BreakableItem",3},{"PlayableBreakableItem",3},{"KiboEgg",4},
  {"AffixBoss",5},{"KiboArea",5},{"FixedEnemies",5},{"RandomEnemies",5},
  {"TransferPointSmall",6},{"TransferPointSecondary",6},{"STP",6},
  {"FishingPoint",7},{"WildBuffPoint",7},{"NestCoopPoint",7},
}

local function clean(value)
  return (tostring(value or ""):gsub("[|\r\n]", " "))
end

local function finite(v)
  return type(v) == "number" and v == v and v ~= math.huge and v ~= -math.huge
end

local function context()
  local W = CS.Lens.Gameplay.Modules.Azur.AzurWorld
  local instance = W and W.Instance
  if not instance then error("World is unavailable") end
  local city = tonumber(instance.CurWorldId) or 0
  local service = W.service
  local map = service and service.map
  if not map then error("World map service is unavailable") end
  return map, city
end

local function origin()
  local EM = CS.Lens.Gameplay.Modules.BigWorld.EntityManager
  local h = EM.ControllingHeroEntity
  if not (h and h:IsValid() and h.entity and h.entity.data) then h = EM.MainPlayer end
  if not (h and h:IsValid() and h.entity and h.entity.data) then error("Controlling hero is not loaded") end
  local p = h.entity.data:GetPosition()
  return tonumber(p.x) or 0, tonumber(p.y) or 0, tonumber(p.z) or 0
end

-- Kibo MapObjectName: spawner display name, else the object type, plus the instance id.
local function objectName(spawner, id, fallback)
  if spawner and spawner > 0 then
    local ok, name = pcall(function()
      local row = CS.Azur.Gameplay.Table.TDWorldSpawnerTable.GetData(spawner, false)
      local text = row and row.name and row.name.value
      return text and tostring(text) or ""
    end)
    if ok and name ~= "" and name ~= "nil" then return clean(name) .. " #" .. id end
  end
  return fallback .. " #" .. id
end

local function scan(map, city)
  local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
  local T = CS.Azur.Gameplay.Table.TDWorldmapTable
  local seen, found = {}, {}
  -- This cycle's eggs as the server lists them (remoteEggs). When known they are the only egg
  -- spots: static KiboEgg objects are nests and the client's dynamic list goes stale.
  local okRemote, remote = pcall(remoteEggs, map, city)
  local known = okRemote and remote.known
  if not okRemote then S.remoteError = clean(remote) end
  for _, spec in ipairs(TYPES) do
    local name, group = spec[1], spec[2]
    if known and name == "KiboEgg" then goto continue end
    -- The JP client lacks some enum members and returns nil for types absent from the map;
    -- Kibo required every member, here a missing type is simply skipped.
    local okIds, ids = pcall(function()
      local enum = E[name]
      if enum == nil then return nil end
      return map:GetObjectsIdByType(city, enum)
    end)
    if okIds and ids then
      for i = 0, (tonumber(ids.Count) or 0) - 1 do
        local id = tonumber(ids[i]) or 0
        if id > 0 and not seen[id] then
          seen[id] = true
          local complete = map:IsObjectComplete(id) == true
          local active = map:IsObjectActive(id) == true
          local x, y, z, spawner
          local okRow, row = pcall(T.GetData, id, city)
          if okRow and row and tonumber(row.id) == id and tonumber(row.cityId) == city then
            local p = row.Position
            x, y, z, spawner = tonumber(p.x), tonumber(p.y), tonumber(p.z), tonumber(row.spawnerId)
          else
            local okDyn, dyn = pcall(function() return map:GetDynamicData(id) end)
            if okDyn and dyn and tonumber(dyn.worldMapId) == id and tonumber(dyn.mapId) == city then
              local p = dyn.pos
              x, y, z, spawner = tonumber(p.x), tonumber(p.y), tonumber(p.z), tonumber(dyn.spawnerId)
            end
          end
          if finite(x) and finite(y) and finite(z) then
            -- KiboEgg map objects are egg spawn spots (often inside nests): the egg itself is a
            -- live entity, so a spot only stands for an egg the player cannot see yet.
            local spot = name == "KiboEgg"
            if spot then S.spots[id] = {x = x, y = y, z = z} end
            found[#found + 1] = {id = id, group = group, x = x, y = y, z = z, spot = spot,
              complete = complete, active = active, label = objectName(spawner, id, name)}
          end
        end
      end
    end
    ::continue::
  end
  -- Wild eggs spawned at run time are entities only. They are keyed by negative entity id, which
  -- S.present checks against the live entity, since the map service may not track them.
  -- Whole-map run-time eggs (Cabbird SpecialKiboMarkers: GetObjectsIdByTypeFromRebornPos) act as
  -- spots: offered while out of sight, where the live entity entry below takes over.
  local okDyn, dyn = false, nil
  if not known then okDyn, dyn = pcall(dynamicEggs, map, city) end
  for _, egg in ipairs(okDyn and dyn or {}) do
    if not seen[egg.id] then
      seen[egg.id] = true
      S.spots[egg.id] = {x = egg.x, y = egg.y, z = egg.z}
      found[#found + 1] = {id = egg.id, group = 4, x = egg.x, y = egg.y, z = egg.z, spot = true,
        complete = egg.complete, active = true, label = egg.label}
    end
  end
  -- This cycle's eggs as the server lists them (MapService remote dynamic query, the same data the
  -- big map's egg nodes use): exactly the filled candidate positions, with a completed flag. When
  -- available they replace the full candidate list below.
  for _, egg in ipairs(okRemote and remote.list or {}) do
    if not seen[egg.id] then
      seen[egg.id] = true
      S.spots[egg.id] = {x = egg.x, y = egg.y, z = egg.z}
      found[#found + 1] = {id = egg.id, group = 4, x = egg.x, y = egg.y, z = egg.z, spot = true,
        complete = egg.complete, active = true, label = egg.label}
    end
  end
  -- Every wild egg candidate position of the scene (AzurPromiliaData world_reborn_pos, generated
  -- egg_points.lua); the server fills a share of them per cycle, so each is a spot to check.
  local points = rawget(_G, "__azur_egg_points")
  local list = (not known) and type(points) == "table" and points.scenes and points.scenes[city] or {}
  for _, p in ipairs(list) do
    local id = EGG_POINT_BASE + p[1]
    if not seen[id] then
      seen[id] = true
      S.spots[id] = {x = p[2], y = p[3], z = p[4]}
      found[#found + 1] = {id = id, group = 4, x = p[2], y = p[3], z = p[4], spot = true,
        complete = false, active = true, label = objectName(p[5], p[1], "KiboEgg")}
    end
  end
  -- Chests spawned at run time (daily random chests, spawner chests): whole-map dynamic objects
  -- plus the live chest entities near the player, both keyed by their world map id.
  for _, name in ipairs(CHEST_TYPES) do
    local okChest, chests = pcall(dynamicEggs, map, city, name)
    for _, chest in ipairs(okChest and chests or {}) do
      if not seen[chest.id] then
        seen[chest.id] = true
        found[#found + 1] = {id = chest.id, group = 1, x = chest.x, y = chest.y, z = chest.z,
          complete = chest.complete, active = true, label = chest.label}
      end
    end
  end
  local okLive, live = pcall(worldChests)
  for _, chest in ipairs(okLive and live or {}) do
    if not seen[chest.wid] then
      seen[chest.wid] = true
      found[#found + 1] = {id = chest.wid, group = 1, x = chest.x, y = chest.y, z = chest.z,
        complete = false, active = true, label = chest.label}
    end
  end
  local okEggs, eggs = pcall(worldEggs)
  for _, egg in ipairs(okEggs and eggs or {}) do
    local id = -egg.entity
    if egg.entity > 0 and not seen[id] then
      seen[id] = true
      found[#found + 1] = {id = id, group = 4, x = egg.x, y = egg.y, z = egg.z,
        complete = false, active = true, label = egg.label}
    end
  end
  return found
end

-- World-map objects and entities farther than this from the player are not streamed in yet, so
-- an "inactive" state or a missing entity there says nothing about whether the target still exists.
local STREAM_RADIUS = 40

local function dist2(ax, ay, az, bx, by, bz)
  return (ax - bx)^2 + (ay - by)^2 + (az - bz)^2
end

-- Still collectable: never a completed object; a streamed (nearby) one must also be active.
local function available(entry, ox, oy, oz)
  if entry.complete then return false end
  return entry.active or dist2(entry.x, entry.y, entry.z, ox, oy, oz) > STREAM_RADIUS^2
end

-- group 0: every group; 1..7: that group; negative: -(sum of 2^group) selects several groups.
local function groupMatches(group, entryGroup)
  if group == 0 then return true end
  if group < 0 then return math.floor((-group) / (2 ^ entryGroup)) % 2 == 1 end
  return entryGroup == group
end

local function nextTarget(group, availableOnly, keyword)
  local map, city = context()
  local ox, oy, oz = origin()
  local visited = S.visited[city] or {}
  S.visited[city] = visited
  local needle = string.lower(tostring(keyword or ""))
  local best, nearest, remaining = nil, math.huge, 0
  for _, entry in ipairs(scan(map, city)) do
    local eligible = not visited[entry.id] and groupMatches(group, entry.group)
      and not (availableOnly and not available(entry, ox, oy, oz))
      -- An egg spot is worth a trip only while it is out of sight and not completed: a streamed-in
      -- spot either holds a live egg (listed as its own entity entry) or is an empty nest.
      and not (entry.spot and (entry.complete or dist2(entry.x, entry.y, entry.z, ox, oy, oz) <= STREAM_RADIUS^2))
    if eligible and needle ~= "" then
      eligible = string.find(string.lower(entry.label), needle, 1, true) ~= nil
        or string.find(tostring(entry.id), needle, 1, true) ~= nil
    end
    if eligible then
      remaining = remaining + 1
      local d = dist2(entry.x, entry.y, entry.z, ox, oy, oz)
      if d < nearest then best, nearest = entry, d end
    end
  end
  if not best then return string.format("NONE|%d", city) end
  return string.format("OK|%d|%.3f|%.3f|%.3f|%d|%d|%s", city, best.x, best.y, best.z, best.id, remaining, best.label)
end

-- "OK|<city>|<x>|<y>|<z>|<id>|<remaining>|<label>", "NONE|<city>" or "ERR|<message>".
function S.next(group, availableOnly, keyword)
  local ok, result = pcall(nextTarget, tonumber(group) or 0, availableOnly == true, keyword)
  if ok then return result end
  return "ERR|" .. clean(result)
end

function S.mark(city, id)
  local visited = S.visited[city] or {}
  S.visited[city] = visited
  visited[id] = true
  return "ok"
end

local arriveSpot  -- egg spot arrival check with an area refresh, defined below

-- After arriving at a collection target: "1" while it can still be collected, "0" once it is
-- completed or, now that it is streamed in, inactive (picked up, despawned). Egg spots answer
-- "WAIT" while their area is being refreshed; the caller asks again shortly.
function S.present(id)
  local ok, result = pcall(function()
    if id < 0 then
      local h = CS.Lens.Gameplay.Modules.BigWorld.EntityManager.GetEntity(-id)
      return (h and h:IsValid()) and "1" or "0"
    end
    local spot = S.spots[id]
    if spot then return arriveSpot(id, spot) end
    local map = context()
    if map:IsObjectComplete(id) == true then return "0" end
    return map:IsObjectActive(id) == true and "1" or "0"
  end)
  if ok then return result end
  return "ERR|" .. clean(result)
end

local function int(value)
  local n = tonumber(value)
  if n then return n end
  local ok, converted = pcall(function() return CS.System.Convert.ToInt32(value) end)
  return ok and tonumber(converted) or nil
end

-- Pet species of a monster config (TDEnemy.petId), cached. MonsterData.config is the TDEnemy row;
-- the enemy table and Kibo's Lua monster template are fallbacks. nil when unknown.
local function monsterPet(d, config)
  S.petOf = S.petOf or {}
  local cached = config > 0 and S.petOf[config]
  if cached ~= nil and cached ~= false then return cached > 0 and cached or nil end
  local pet = nil
  pcall(function() pet = int(d.config.petId) end)
  if not (pet and pet > 0) and config > 0 then
    pcall(function()
      local row = CS.Azur.Gameplay.Table.TDEnemyTable.GetData(config, false)
      if row and int(row.id) == config then pet = int(row.petId) end
    end)
  end
  if not (pet and pet > 0) and config > 0 then
    pcall(function()
      local gt = rawget(_G, "L_GameTpl")
      local mt = gt and gt.getMonsterTpl and gt:getMonsterTpl()
      local row = mt and mt:getTplById(config)
      pet = row and int(row.petId)
    end)
  end
  if config > 0 then S.petOf[config] = pet or 0 end
  return pet and pet > 0 and pet or nil
end

-- Live (valid, not dead) monster entities: {x, y, z, entity, config, pet, name}.
-- Azur: monsters never captured, killed or waited for (宝箱怪 ミミック, species 500602 / enemy 310670).
local BLOCKED_PETS, BLOCKED_CONFIGS, BLOCKED_NAMES = {[500602] = true}, {[310670] = true}, {"ミミック", "宝箱怪"}
local function blockedMonster(pet, config, name)
  if BLOCKED_PETS[tonumber(pet) or 0] or BLOCKED_CONFIGS[tonumber(config) or 0] then return true end
  local text = tostring(name or "")
  for _, item in ipairs(BLOCKED_NAMES) do
    if text:find(item, 1, true) then return true end
  end
  return false
end

local function liveMonsters()
  local EM = CS.Lens.Gameplay.Modules.BigWorld.EntityManager
  local all = EM.GetAllMonsters()
  local out = {}
  for i = 0, (tonumber(all and all.Count) or 0) - 1 do
    pcall(function()
      local h = all[i]
      if not (h and h:IsValid() and h.entity and h.entity.data) then return end
      local d = h.entity.data
      local id = tonumber(d.entityId) or 0
      if id <= 0 or EM.IsEntityDead(id) then return end
      local p = d:GetPosition()
      local x, y, z = tonumber(p.x), tonumber(p.y), tonumber(p.z)
      if finite(x) and finite(y) and finite(z) then
        local config = tonumber(d.configId) or 0
        local name = ""
        pcall(function() name = clean(d.configName) end)
        local pet = monsterPet(d, config)
        if blockedMonster(pet, config, name) then return end
        out[#out + 1] = {x = x, y = y, z = z, entity = id, config = config, pet = pet, name = name}
      end
    end)
  end
  return out
end

-- Kibo route stop check: "<live kibo of the species within radius of the point>|<player distance
-- to the point>|<stream radius>". pet > 0 counts only that species (monsters whose species cannot
-- be read still count, so an unreadable client never skips a live stop). Monster entities exist
-- only near the player, so a zero count is evidence of absence only within the stream radius.
function S.alive(x, y, z, radius, pet)
  local ok, result = pcall(function()
    local ox, oy, oz = origin()
    local limit = (tonumber(radius) or 30)^2
    local want = tonumber(pet) or 0
    local count = 0
    for _, m in ipairs(liveMonsters()) do
      if dist2(m.x, m.y, m.z, x, y, z) <= limit and (want <= 0 or m.pet == nil or m.pet == want) then
        count = count + 1
      end
    end
    return string.format("%d|%.1f|%d", count, math.sqrt(dist2(x, y, z, ox, oy, oz)), STREAM_RADIUS)
  end)
  if ok then return result end
  return "ERR|" .. clean(result)
end

-- Wild kibo eggs are spawned at run time (spawners 5500xx, object type KiboEgg), so they are not in
-- the static map index GetObjectsIdByType reads; they exist as live world entities whose
-- WorldEntityData.worldType is KiboEgg. Only entities streamed in near the player are listed.
-- {x, y, z, entity, wid, spawner, label}
function worldEggs()
  local out = {}
  local egg = int(CS.Lens.Gameplay.Modules.Azur.EWorldObjectType.KiboEgg)
  if not egg then return out end
  local EM = CS.Lens.Gameplay.Modules.BigWorld.EntityManager
  local all = EM.GetAllEntities()
  local map = nil
  pcall(function() map = context() end)
  for i = 0, (tonumber(all and all.Count) or 0) - 1 do
    pcall(function()
      local h = all[i]
      if not (h and h:IsValid() and h.entity and h.entity.data) then return end
      local d = h.entity.data
      if int(d.worldType) ~= egg then return end
      local wid = 0
      pcall(function() wid = tonumber(d.worldMapId) or 0 end)
      if map and wid > 0 and map:IsObjectComplete(wid) == true then return end
      local p = d:GetPosition()
      local x, y, z = tonumber(p.x), tonumber(p.y), tonumber(p.z)
      if not (finite(x) and finite(y) and finite(z)) then return end
      local spawner = 0
      pcall(function() spawner = tonumber(d.spawnerId) or 0 end)
      local id = tonumber(d.entityId) or 0
      out[#out + 1] = {x = x, y = y, z = z, entity = id, wid = wid, spawner = spawner,
        label = objectName(spawner, wid > 0 and wid or id, "KiboEgg")}
    end)
  end
  return out
end

-- Live chest entities ({x, y, z, entity, wid, spawner, label}); completed ones are left out.
function worldChests()
  local out = {}
  local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
  local wanted = {}
  for _, name in ipairs(CHEST_TYPES) do
    local v = E[name] ~= nil and int(E[name]) or nil
    if v then wanted[v] = name end
  end
  local all = CS.Lens.Gameplay.Modules.BigWorld.EntityManager.GetAllEntities()
  local map = nil
  pcall(function() map = context() end)
  for i = 0, (tonumber(all and all.Count) or 0) - 1 do
    pcall(function()
      local h = all[i]
      if not (h and h:IsValid() and h.entity and h.entity.data) then return end
      local d = h.entity.data
      local name = wanted[int(d.worldType) or -1]
      if not name then return end
      local wid = 0
      pcall(function() wid = tonumber(d.worldMapId) or 0 end)
      if wid <= 0 or (map and map:IsObjectComplete(wid) == true) then return end
      local p = d:GetPosition()
      local x, y, z = tonumber(p.x), tonumber(p.y), tonumber(p.z)
      if not (finite(x) and finite(y) and finite(z)) then return end
      local spawner = 0
      pcall(function() spawner = tonumber(d.spawnerId) or 0 end)
      out[#out + 1] = {x = x, y = y, z = z, entity = tonumber(d.entityId) or 0, wid = wid, spawner = spawner,
        label = objectName(spawner, wid, name)}
    end)
  end
  return out
end

-- Run-time spawned KiboEgg objects across the whole map: MapService.GetObjectsIdByTypeFromRebornPos
-- lists them (GetObjectsIdByType only indexes table objects) and WorldMapMgr.GetWorldMapCreatePos
-- gives each spawn position; both found in Cabbird's SpecialKiboMarkers map scan.
-- {id, x, y, z, complete, label}
function dynamicEggs(map, city, typeName)
  local out = {}
  typeName = typeName or "KiboEgg"
  local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
  local enum = E[typeName]
  if enum == nil then return out end
  local ids = map:GetObjectsIdByTypeFromRebornPos(enum)  -- null when the type has none
  if not ids then return out end
  local mgr = CS.Lens.Gameplay.Modules.Azur.AzurWorld.WorldMapMgr
  if not mgr then return out end
  local zero = CS.UnityEngine.Vector3.zero
  for i = 0, (tonumber(ids.Count) or 0) - 1 do
    pcall(function()
      local id = tonumber(ids[i]) or 0
      if id <= 0 then return end
      -- The position is a by-reference Vector3: xLua takes it as an argument for ref and
      -- returns it after the result either way.
      local okPos, found, p = pcall(function() return mgr:GetWorldMapCreatePos(id, zero) end)
      if not (okPos and found) then okPos, found, p = pcall(function() return mgr:GetWorldMapCreatePos(id) end) end
      if not (okPos and found and p) then return end
      local x, y, z = tonumber(p.x), tonumber(p.y), tonumber(p.z)
      if not (finite(x) and finite(y) and finite(z)) or (x == 0 and y == 0 and z == 0) then return end
      local spawner = 0
      pcall(function()
        local dyn = map:GetDynamicData(id)
        spawner = dyn and tonumber(dyn.spawnerId) or 0
      end)
      out[#out + 1] = {id = id, x = x, y = y, z = z, complete = map:IsObjectComplete(id) == true,
        label = objectName(spawner, id, typeName)}
    end)
  end
  return out
end

-- This cycle's KiboEgg objects of the scene from the server (dump: MapService
-- GetRemoteDynamicObjectsIdByType -> protocol 9199/9200 SCDynamicObjInfosSync, cached per scene).
-- Verified on JP map 101: 30 ids, one per filled world_reborn_pos candidate, each with its
-- refresh position id, server born position and a completed flag; a completed one had no egg.
-- MapService.RequestRemoteDynamicObjects never asks again while m_RemoteDynamicObjCache holds the
-- scene, and the reply handler only empties the scene's list in m_RemoteDynamicCallbacks instead of
-- removing it, which also blocks a new request: the game itself drops them on day change only. So
-- a refresh removes the scene from the three private dictionaries first (no reply pending), then
-- requests again. Until the reply lands the previous list (S.remoteSnap) stands in.
-- {known = bool, fresh = bool, list = {{id, x, y, z, complete, active, posId, label}}}
local REMOTE_INTERVAL = 20
S.remoteAt = S.remoteAt or {}
S.remoteSnap = S.remoteSnap or {}
S.remoteSent = S.remoteSent or {}   -- city -> os.clock() of a refresh whose reply is not read yet
S.remoteFresh = S.remoteFresh or {} -- city -> os.clock() the refreshed list was first read

local function privateField(obj, name)
  local flags = CS.System.Reflection.BindingFlags.__CastFrom(52)  -- Instance | Public | NonPublic
  local field = obj:GetType():GetField(name, flags)
  return field and field:GetValue(obj)
end

local function requestRemote(map, city)
  local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
  local okDrop, dropErr = pcall(function()
    local callbacks = privateField(map, "m_RemoteDynamicCallbacks")
    if callbacks and callbacks:ContainsKey(city) then
      local pending = callbacks:get_Item(city)
      if pending and (tonumber(pending.Count) or 0) > 0 then error("pending") end
      callbacks:Remove(city)
    end
    for _, name in ipairs({"m_RemoteDynamicObjCache", "m_RemoteServerDataCache"}) do
      local cache = privateField(map, name)
      if cache then cache:Remove(city) end
    end
  end)
  local pending = not okDrop and string.find(tostring(dropErr), "pending", 1, true) ~= nil
  if pending then return false end
  -- Without the drop the request only fills a scene not cached yet (first query of the scene).
  if not okDrop then S.remoteError = clean(dropErr) end
  local okReq, err = pcall(function() map:GetRemoteDynamicObjectsIdByType(city, E.KiboEgg, nil) end)
  if not okReq then S.remoteError = clean(err) return false end
  if okDrop then S.remoteSent[city] = os.clock() end
  return okDrop
end

-- force: refresh now (arrival checks) instead of every REMOTE_INTERVAL seconds.
function remoteEggs(map, city, force)
  local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
  local now = os.clock()
  local last = S.remoteAt[city]
  if force or not last or now - last >= REMOTE_INTERVAL then
    S.remoteAt[city] = now
    requestRemote(map, city)
  end
  local result = {known = false, fresh = false, list = {}}
  local ids = map:GetCachedRemoteDynamicObjectsIdByType(city, E.KiboEgg)
  local count = ids and (tonumber(ids.Count) or 0) or 0
  if count == 0 then
    -- Waiting for the reply to a refresh: the previous list, unless the reply is overdue.
    local sent = S.remoteSent[city]
    local snap = S.remoteSnap[city]
    if snap and sent and now - sent < 10 then
      return {known = snap.known, fresh = false, list = snap.list}
    end
    return result
  end
  if S.remoteSent[city] then
    S.remoteSent[city] = nil
    S.remoteFresh[city] = now
  end
  result.known = true
  -- Candidate positions by reborn position id, for ids without a server born position.
  local byPos = {}
  local points = rawget(_G, "__azur_egg_points")
  for _, p in ipairs(type(points) == "table" and points.scenes and points.scenes[city] or {}) do
    byPos[p[1]] = p
  end
  for i = 0, count - 1 do
    pcall(function()
      local id = tonumber(ids[i]) or 0
      if id <= 0 then return end
      local posId = tonumber(map:GetDynamicRefreshPosId(city, id)) or 0
      local active = map:IsDynamicObjectActive(city, id) == true
      local complete, x, y, z = false, nil, nil, nil
      local sd = map:GetRemoteServerData(city, id)
      if sd then
        complete = sd.complete == true
        if sd.hasBornPositionSet == true then
          local p = sd.bornPosition
          x, y, z = tonumber(p.x), tonumber(p.y), tonumber(p.z)
        end
      end
      local spawner = 0
      pcall(function()
        local cfg = map:GetRemoteDynamicData(city, id)
        spawner = cfg and tonumber(cfg.spawnerId) or 0
      end)
      local row = byPos[posId]
      if not (finite(x) and finite(y) and finite(z)) or (x == 0 and y == 0 and z == 0) then
        if not row then return end
        x, y, z = row[2], row[3], row[4]
      end
      if spawner <= 0 and row then spawner = row[5] end
      result.list[#result.list + 1] = {id = id, x = x, y = y, z = z, complete = complete,
        active = active, posId = posId, label = objectName(spawner, id, "KiboEgg")}
    end)
  end
  result.fresh = S.remoteFresh[city] ~= nil
  S.remoteSnap[city] = {known = true, list = result.list}
  return result
end

-- Refreshes the server egg list now (radar searches call this before asking the server).
function S.refreshEggs()
  local ok, err = pcall(function()
    local map, city = context()
    S.remoteAt[city] = os.clock()
    requestRemote(map, city)
  end)
  return ok and "OK" or ("ERR|" .. clean(err))
end

-- Area refresh by mounting or dismounting (player report: eggs near a teleport target show up
-- late, and appear at once after switching character or getting on or off the mount). Dump:
-- AzurWorld.mountMgr (MountManager, exported to xLua) ReqRideMount(ulong mountId, failCallback,
-- successCallback, doRecord, inAir) / ReqLeaveMount(isForce, callback) / GetRideMountId /
-- GetEquipMountId. The second toggle restores the original state.
local function mountManager()
  local mm = CS.Lens.Gameplay.Modules.Azur.AzurWorld.mountMgr
  if not mm then error("Mount manager is unavailable") end
  return mm
end

local function rideMount(mm, mountId)
  local ok = pcall(function() mm:ReqRideMount(mountId, nil, nil, false, false) end)
  if not ok then mm:ReqRideMount(mountId) end
end

local function mountToggle(state)
  local mm = mountManager()
  local riding = mm:GetRideMountId()
  if (tonumber(riding) or 0) ~= 0 then
    mm:ReqLeaveMount(false, nil)
    state.rideBack = riding
  else
    local equip = mm:GetEquipMountId()
    if (tonumber(equip) or 0) == 0 then error("No mount is equipped") end
    rideMount(mm, equip)
    state.leaveBack = true
  end
end

local function mountBack(state)
  local mm = mountManager()
  if state.rideBack then rideMount(mm, state.rideBack)
  elseif state.leaveBack then mm:ReqLeaveMount(false, nil) end
end

-- Manual area refresh (the Teleport window's button): refresh the server egg list and toggle the
-- mount; the plugin calls S.areaBack about two seconds later to restore the original state.
S.area = nil

function S.areaRefresh()
  local ok, err = pcall(function()
    local map, city = context()
    S.remoteAt[city] = os.clock()
    requestRemote(map, city)
    local state = {}
    mountToggle(state)
    S.area = state
  end)
  if ok then return "OK" end
  S.arrivalError = clean(err)
  return "ERR|" .. S.arrivalError
end

function S.areaBack()
  local state = S.area
  S.area = nil
  if not state then return "OK" end
  local ok, err = pcall(mountBack, state)
  if ok then return "OK" end
  S.arrivalError = clean(err)
  return "ERR|" .. S.arrivalError
end

local REMOTE_WAIT = 2   -- seconds for the refreshed server egg list

local function liveEggAt(spot)
  for _, egg in ipairs(worldEggs()) do
    if dist2(egg.x, egg.y, egg.z, spot.x, spot.y, spot.z) <= 36 then return true end
  end
  return false
end

-- Egg spot arrival: refresh the server egg list; a spot it lists as empty (absent or completed)
-- is skipped. "1" live egg here, "2" the server lists an open egg not streamed in yet (the area
-- refresh button shows it), "0" empty, "WAIT" still waiting for the list. Without a reply in time
-- the spot is kept ("2"): better a wasted dwell than a skipped egg.
function arriveSpot(id, spot)
  local now = os.clock()
  local a = S.arrival
  -- A check left behind by a stopped traversal starts over.
  if not a or a.id ~= id or now - a.t0 > 30 then
    local map, city = context()
    a = {id = id, city = city, t0 = now}
    S.arrival = a
    S.remoteAt[city] = now
    requestRemote(map, city)
  end
  local function finish(result)
    S.arrival = nil
    return result
  end
  if liveEggAt(spot) then return finish("1") end
  -- Reading the cache marks the list fresh once the reply has landed.
  local remote = remoteEggs(context(), a.city)
  if (S.remoteFresh[a.city] or -1) >= a.t0 then
    for _, egg in ipairs(remote.list) do
      if not egg.complete and dist2(egg.x, egg.y, egg.z, spot.x, spot.y, spot.z) <= 36 then return finish("2") end
    end
    return finish("0")
  end
  if now - a.t0 >= REMOTE_WAIT then return finish("2") end
  return "WAIT"
end

-- Position of a world-map object from its table row, else its dynamic data.
local function objectPosition(map, city, id)
  local okRow, row = pcall(CS.Azur.Gameplay.Table.TDWorldmapTable.GetData, id, city)
  if okRow and row and tonumber(row.id) == id then
    local p = row.Position
    return tonumber(p.x), tonumber(p.y), tonumber(p.z)
  end
  local okDyn, dyn = pcall(function() return map:GetDynamicData(id) end)
  if okDyn and dyn and tonumber(dyn.worldMapId) == id then
    local p = dyn.pos
    return tonumber(p.x), tonumber(p.y), tonumber(p.z)
  end
end

-- The EnemyGroupSync behind an enemy-group object's server data (Kibo game_snapshot.cpp
-- CreatureMapInfo reads ObjectServerData._syncData). The field is private, so reflection is the
-- fallback when xLua does not expose it.
local function groupSync(map, id)
  local server = map:GetServerData(id)
  if not server then return nil end
  local ok, sync = pcall(function() return server._syncData end)
  if not (ok and sync) then
    ok, sync = pcall(function()
      local flags = CS.System.Reflection.BindingFlags.__CastFrom(52)  -- Instance | Public | NonPublic
      local field = server:GetType():GetField("_syncData", flags)
      return field and field:GetValue(server)
    end)
  end
  if not (ok and sync) then return nil end
  local special = 0
  if not pcall(function() special = tonumber(sync.SpecialType) or 0 end) then return nil end
  local colorful = 0
  pcall(function() colorful = tonumber(sync.ColorfulId) or 0 end)
  return {special = special, colorful = colorful}
end

local ENEMY_TYPES = {"FixedEnemies", "RandomEnemies", "KiboArea", "AffixBoss"}

-- Kibo special-type names (game_snapshot.cpp CreatureMapInfo).
local function specialTag(special, colorful)
  if special == 1 then return "异色" elseif special == 2 then return "闪光"
  elseif special == 3 then return "闪光异色" elseif special == 4 then return "星彩"
  elseif special == 5 then return "闪光星彩" elseif colorful > 0 then return "星彩" end
end

-- Targets of the game's special kibo HUD (AzurWorld.SpecialMonsterHudManager): the ids its public
-- CollectActiveMainScreenTipsTargets reports plus every enemy group of the map it knows through
-- TryGetMainScreenTipsTarget (out position, entity id, state). {{id, x, y, z, state}}
local function hudTargets(map, city)
  local out, seen = {}, {}
  local mgr = CS.Lens.Gameplay.Modules.Azur.AzurWorld.SpecialMonsterHudManager
  if not mgr then return out end
  local function add(id)
    if id <= 0 or seen[id] then return end
    local okGet, found, pos, _, state = pcall(function() return mgr:TryGetMainScreenTipsTarget(id) end)
    if not (okGet and found == true) then return end
    seen[id] = true
    local x, y, z
    if pos then x, y, z = tonumber(pos.x), tonumber(pos.y), tonumber(pos.z) end
    if not (finite(x) and finite(y) and finite(z)) or (x == 0 and y == 0 and z == 0) then
      x, y, z = objectPosition(map, city, id)
    end
    out[#out + 1] = {id = id, x = x, y = y, z = z, state = tonumber(state) or int(state) or -1}
  end
  pcall(function()
    local list = CS.System.Collections.Generic.List(CS.System.Int32)()
    mgr:CollectActiveMainScreenTipsTargets(list)
    for i = 0, (tonumber(list.Count) or 0) - 1 do add(tonumber(list[i]) or 0) end
  end)
  local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
  for _, name in ipairs(ENEMY_TYPES) do
    pcall(function()
      local enum = E[name]
      local ids = enum ~= nil and map:GetObjectsIdByType(city, enum) or nil
      for i = 0, (ids and tonumber(ids.Count) or 0) - 1 do add(tonumber(ids[i]) or 0) end
    end)
  end
  return out
end

-- Diagnostic: the special kibo HUD targets and the remote egg list of the current map.
-- LuaConsole helper: battle properties (EBattlePropertyType ids, default crit rate 7, crit damage
-- 8, crit defense 102, ATK 1, MAXHP 5) of the controlling hero and every Kibo entity in range.
-- Each id shows the current value, the ratio read and the base value of its BattlePropertyData.
function S.kiboStats(radius, ids)
  local ok, result = pcall(function()
    radius = tonumber(radius) or 30
    local wanted = {}
    if type(ids) == "table" then
      for _, id in ipairs(ids) do wanted[#wanted + 1] = {tonumber(id), tostring(id)} end
    else
      wanted = {{7, "CRI"}, {8, "CRI_DMG"}, {102, "CRI_DEF"}, {1, "ATK"}, {5, "MAXHP"}}
    end
    local EM = CS.Lens.Gameplay.Modules.BigWorld.EntityManager
    local function props(d)
      local ap = d.aliveProperty
      if not ap then return "no aliveProperty" end
      local parts = {}
      for _, item in ipairs(wanted) do
        local id, name = item[1], item[2]
        local cur, ratio, base = "?", "?", "?"
        pcall(function() cur = string.format("%.4f", ap:GetBattlePropertyCurrentValue(id)) end)
        pcall(function() ratio = string.format("%.4f", ap:GetBattlePropertyCurrentValue(id, true)) end)
        pcall(function()
          local bd = ap:GetBattlePropertyData(id)
          if bd then base = string.format("%.4f%s", bd.baseValue, bd.isRatio and "(ratio)" or "") end
        end)
        parts[#parts + 1] = string.format("%s=%s ratio=%s base=%s", name, cur, ratio, base)
      end
      return table.concat(parts, " | ")
    end
    -- Wild Kibo in the world are MonsterData entities whose TDEnemy row names a pet species;
    -- HeroData / PetData are the player's own characters and Kibo, listed for comparison and
    -- tagged with what EntityManager reports as controlled.
    local function handleId(h)
      local id = 0
      pcall(function() if h and h:IsValid() then id = tonumber(h.entity.data.entityId) or 0 end end)
      return id
    end
    local controlHero, controlling, mainPlayer, controlPet =
      handleId(EM.ControllingHeroEntity), handleId(EM.ControllingEntity), handleId(EM.MainPlayer),
      handleId(EM.ControllingPetEntity)
    local hx, hy, hz = origin()
    local own, wild = {}, {}
    local all = EM.GetAllEntities()
    for i = 0, (tonumber(all and all.Count) or 0) - 1 do
      pcall(function()
        local h = all[i]
        if not (h and h:IsValid() and h.entity and h.entity.data) then return end
        local d = h.entity.data
        local class = d:GetType().Name
        local id, config = tonumber(d.entityId) or 0, tonumber(d.configId) or 0
        local pet = class:find("Monster", 1, true) and monsterPet(d, config)
        local mine = class:find("Hero", 1, true) or class:find("Player", 1, true) or class == "PetData"
        if not (mine or pet or class:find("KiBo", 1, true)) then return end
        local p = d:GetPosition()
        local distance = math.sqrt(dist2(tonumber(p.x), tonumber(p.y), tonumber(p.z), hx, hy, hz))
        if distance > radius then return end
        local name = ""
        pcall(function() name = clean(d.configName) end)
        local tags = {}
        if id == controlHero then tags[#tags + 1] = "controlling-hero" end
        if id == controlling and id ~= controlHero then tags[#tags + 1] = "controlling" end
        if id == mainPlayer then tags[#tags + 1] = "main-player" end
        if id == controlPet then tags[#tags + 1] = "controlling-pet" end
        if pet then tags[#tags + 1] = "pet=" .. pet end
        if EM.IsEntityDead(id) then tags[#tags + 1] = "dead" end
        local line = string.format("[%s %d cfg=%d %.1fm %s%s] %s", class, id, config, distance, name,
          #tags > 0 and (" " .. table.concat(tags, ",")) or "", props(d))
        local list = mine and own or wild
        list[#list + 1] = {d = distance, text = line}
      end)
    end
    local lines = {}
    for _, group in ipairs({{"own", own}, {"wild", wild}}) do
      table.sort(group[2], function(a, b) return a.d < b.d end)
      lines[#lines + 1] = string.format("== %s (%d within %d m)", group[1], #group[2], radius)
      for _, row in ipairs(group[2]) do lines[#lines + 1] = row.text end
    end
    return table.concat(lines, "\n")
  end)
  return ok and result or ("ERR|" .. clean(result))
end

-- Individual data the server sends for wild Kibo hit by the game's own scan (dump: AzurWorld.ScanMgr,
-- ScanManager.m_m_tempScanMonsterNews Dictionary<ulong uuid, Protocal.Cs.CatchPetInfo>: grade, rank,
-- geneSize, geneInfos {pos, geneId, geneLv}, comprehensions {attrId, value, level, initLevel};
-- m_tempScanMonster maps the uuid to the entity). ScanManager.ResetScan clears both a few seconds
-- after the scan, so the Teleport plugin calls S.scanPoll twice a second to keep a copy here.
S.scanSeen = S.scanSeen or {}
S.scanStats = S.scanStats or {polls = 0, max = 0}
S.scanUuids = S.scanUuids or {}  -- tostring(uuid) -> {uuid, entity}: monsters the game's scan hit

local function attrName(id)
  local name = tostring(id)
  pcall(function()
    local t = typeof(CS.Lens.Gameplay.Modules.BigWorld.EBattlePropertyType)
    name = tostring(CS.System.Enum.ToObject(t, id)):gsub(":.*", "")
  end)
  return name
end

-- Copies one Protocal.Cs.CatchPetInfo (and the entity it belongs to, when known) into S.scanSeen.
local function recordPetInfo(info, source, handle)
  local key = tostring(info.uuid)
  if S.scanSeen[key] then return end
  local row = {uuid = key, source = source, t = os.clock(), grade = tostring(info.grade), rank = tostring(info.rank),
               geneSize = tostring(info.geneSize), genes = {}, comps = {}}
  pcall(function()
    for g = 0, (tonumber(info.geneInfos.Count) or 0) - 1 do
      local gene = info.geneInfos[g]
      row.genes[#row.genes + 1] = string.format("pos%s:%s/lv%s", tostring(gene.pos), tostring(gene.geneId), tostring(gene.geneLv))
    end
  end)
  pcall(function()
    for c = 0, (tonumber(info.comprehensions.Count) or 0) - 1 do
      local comp = info.comprehensions[c]
      local id = tonumber(comp.attrId) or 0
      row.comps[#row.comps + 1] = string.format("%s(%d)=%s lv%s/init%s", attrName(id), id, tostring(comp.value),
        tostring(comp.level), tostring(comp.initLevel))
    end
  end)
  pcall(function()
    if not (handle and handle:IsValid() and handle.entity and handle.entity.data) then return end
    local d = handle.entity.data
    local p = d:GetPosition()
    row.entity, row.config = tonumber(d.entityId) or 0, tonumber(d.configId) or 0
    row.pet = monsterPet(d, row.config)
    row.x, row.y, row.z = tonumber(p.x), tonumber(p.y), tonumber(p.z)
    pcall(function() row.name = clean(d.configName) end)
  end)
  S.scanSeen[key] = row
end

-- Sources: the scan cache (ScanManager, filled by BattleParser.OnSocket_10751 ->
-- ParseScanCatchPetInfo for scanned monsters) and the catch flow's own copy
-- (AzurWorld.PetCatchManagerMgr.m_instance.m_CachedPetInfos, target m_monsterEntity).
function S.scanPoll()
  local stats = S.scanStats
  stats.polls = stats.polls + 1
  stats.at = os.clock()
  local ok, result = pcall(function()
    local found = 0
    local scan = CS.Lens.Gameplay.Modules.Azur.AzurWorld.ScanMgr
    if scan then
      local news = privateField(scan, "m_m_tempScanMonsterNews")
      local monsters = privateField(scan, "m_tempScanMonster")
      local count = news and tonumber(news.Count) or 0
      local seen = monsters and tonumber(monsters.Count) or 0
      if count > stats.max then stats.max = count end
      if seen > (stats.maxMonsters or 0) then stats.maxMonsters = seen end
      -- xLua finds no get_Item on these generic dictionaries: copy keys and values out instead
      -- (both enumerate in the same order).
      local handles = {}
      if seen > 0 then
        local ids = CS.System.Array.CreateInstance(typeof(CS.System.UInt64), seen)
        local values = CS.System.Array.CreateInstance(typeof(CS.Lens.Gameplay.Modules.BigWorld.EntityHandle), seen)
        monsters.Keys:CopyTo(ids, 0)
        monsters.Values:CopyTo(values, 0)
        for i = 0, seen - 1 do
          local uuid = ids:GetValue(i)
          local h = values:GetValue(i)
          local entity = 0
          pcall(function() if h and h:IsValid() then entity = tonumber(h.entity.data.entityId) or 0 end end)
          handles[tostring(uuid)] = h
          S.scanUuids[tostring(uuid)] = {uuid = uuid, entity = entity}
        end
      end
      if count > 0 then
        local keys = CS.System.Array.CreateInstance(typeof(CS.System.UInt64), count)
        local infos = CS.System.Array.CreateInstance(typeof(CS.Protocal.Cs.CatchPetInfo), count)
        news.Keys:CopyTo(keys, 0)
        news.Values:CopyTo(infos, 0)
        for i = 0, count - 1 do
          recordPetInfo(infos:GetValue(i), "scan", handles[tostring(keys:GetValue(i))])
          found = found + 1
        end
      end
    end
    local catch = CS.Lens.Gameplay.Modules.Azur.AzurWorld.PetCatchManagerMgr
    local instance = catch and privateField(catch, "m_instance")
    local cached = instance and privateField(instance, "m_CachedPetInfos")
    local count = cached and tonumber(cached.Count) or 0
    if count > (stats.maxCatch or 0) then stats.maxCatch = count end
    if count > 0 then
      local handle = nil
      pcall(function() handle = privateField(instance, "m_monsterEntity") end)
      for i = 0, count - 1 do
        recordPetInfo(cached[i], "catch", handle)
        found = found + 1
      end
    end
    return found
  end)
  if not ok then stats.error, stats.errorAt = clean(result), os.clock() end
  return ok and tostring(result) or ("ERR|" .. clean(result))
end

-- LuaConsole helper: asks the server for the individual data of every monster the game's scan has
-- hit (S.scanUuids) whose entity is still loaded, the way ScanManager.SendScanPetInfo does it
-- (dump): NetManager.SendMessage(CSProtoGetCatchPetInfo 11030, CSGetCatchPetInfo {tarIds = uuids,
-- dayWeather = GameTime.GetServerPeriod(), reason = 1, petLenId = 0}), but without its client-side
-- scan level checks (WorldAdapter.CheckCanScanPet / CheckShowScanPet). The reply is recorded into
-- S.scanSeen as source "forced"; scanPets() shows it.
S.forced = S.forced or {}

function S.scanRequest()
  local ok, result = pcall(function()
    local EM = CS.Lens.Gameplay.Modules.BigWorld.EntityManager
    local List = CS.System.Collections.Generic.List(CS.System.UInt64)
    local ids = List()
    local names = {}
    for _, row in pairs(S.scanUuids) do
      local live = false
      pcall(function()
        local h = EM.GetEntity(row.entity)
        live = h and h:IsValid() and not EM.IsEntityDead(row.entity)
      end)
      if live then
        ids:Add(row.uuid)
        names[#names + 1] = tostring(row.uuid) .. "/" .. row.entity
      end
    end
    if #names == 0 then error("No scanned monster is loaded; use the game's scan near the Kibo first") end
    local msg = CS.Protocal.Cs.CSGetCatchPetInfo()
    msg.tarIds = ids:ToArray()
    local period = 0
    pcall(function() period = int(CS.Lens.Gameplay.Modules.Azur.GameTime.GetServerPeriod()) or 0 end)
    msg.dayWeather = period
    msg.reason = 1
    msg.petLenId = 0
    local state = {sent = os.clock(), count = #names}
    S.forced = state
    local function onReply(code, data)
      state.code, state.at = tonumber(code) or code, os.clock()
      local okRead, err = pcall(function()
        local pets = data and data.pets
        state.pets = pets and tonumber(pets.Count) or 0
        state.reason = data and tostring(data.reason)
        for i = 0, (state.pets or 0) - 1 do
          local info = pets[i]
          local handle = nil
          pcall(function()
            local row = S.scanUuids[tostring(info.uuid)]
            if row then handle = EM.GetEntity(row.entity) end
          end)
          recordPetInfo(info, "forced", handle)
        end
      end)
      if not okRead then state.error = clean(err) end
    end
    local proto = CS.Protocal.ProtoID.CSProtoIDType.CSProtoGetCatchPetInfo
    local NM = CS.Azur.Gameplay.Core.Net.NetManager
    local sentWithCallback = pcall(function() NM.SendMessage(proto, msg, onReply, true) end)
    if not sentWithCallback then
      NM.SendMessage(proto, msg)
      state.noCallback = true
    end
    return string.format("sent CSGetCatchPetInfo for %d monster(s), period=%s%s: %s", #names, tostring(period),
      state.noCallback and " (no reply callback; the reply only lands in the scan cache)" or "",
      table.concat(names, " "))
  end)
  return ok and result or ("ERR|" .. clean(result))
end

-- LuaConsole helper: every wild Kibo scanned so far (newest first); scanPets(true) clears the list.
function S.scanPets(clear)
  local ok, result = pcall(function()
    S.scanPoll()
    local rows = {}
    for _, row in pairs(S.scanSeen) do rows[#rows + 1] = row end
    if clear then S.scanSeen = {} end
    table.sort(rows, function(a, b) return a.t > b.t end)
    local hx, hy, hz = origin()
    local st = S.scanStats
    local lines = {string.format("== scanned wild Kibo: %d%s", #rows, clear and " (list cleared)" or ""),
      string.format("   polls=%d (last %.1fs ago) max scan pet infos=%d max scanned monsters=%d max catch pet infos=%d%s",
        st.polls, os.clock() - (st.at or os.clock()), st.max, st.maxMonsters or 0, st.maxCatch or 0,
        st.error and string.format(" last error %.0fs ago: %s", os.clock() - st.errorAt, st.error) or "")}
    local f = S.forced
    if f and f.sent then
      lines[#lines + 1] = f.at and string.format("   forced request: reply %.1fs after sending, code=%s reason=%s pets=%s%s",
          f.at - f.sent, tostring(f.code), tostring(f.reason), tostring(f.pets), f.error and (" error: " .. f.error) or "")
        or string.format("   forced request: sent %.1fs ago for %d monster(s), no reply yet%s", os.clock() - f.sent, f.count,
          f.noCallback and " (sent without a callback)" or "")
    end
    for _, row in ipairs(rows) do
      local where = "entity unknown"
      if row.entity then
        local live = false
        pcall(function()
          local h = CS.Lens.Gameplay.Modules.BigWorld.EntityManager.GetEntity(row.entity)
          live = h and h:IsValid() and true or false
        end)
        where = string.format("entity %d cfg=%d pet=%s %.1fm %s%s", row.entity, row.config, tostring(row.pet or "?"),
          math.sqrt(dist2(row.x, row.y, row.z, hx, hy, hz)), row.name or "", live and "" or " (gone)")
      end
      lines[#lines + 1] = string.format("[%s %s] %s grade=%s rank=%s genes=%s", row.source or "scan", row.uuid, where,
        row.grade, row.rank, row.geneSize)
      if #row.genes > 0 then lines[#lines + 1] = "  genes " .. table.concat(row.genes, " ") end
      if #row.comps > 0 then lines[#lines + 1] = "  comprehension " .. table.concat(row.comps, " ") end
    end
    return table.concat(lines, "\n")
  end)
  return ok and result or ("ERR|" .. clean(result))
end

function S.hud()
  local ok, result = pcall(function()
    local map, city = context()
    local ox, oy, oz = origin()
    local lines = {}
    local targets = hudTargets(map, city)
    lines[#lines + 1] = string.format("city %d, hud targets %d", city, #targets)
    for _, t in ipairs(targets) do
      local okSync, sync = pcall(groupSync, map, t.id)
        if not okSync then sync = nil end
      lines[#lines + 1] = string.format("  %d state=%d %.0fm special=%s colorful=%s", t.id, t.state,
        math.sqrt(dist2(t.x or 0, t.y or 0, t.z or 0, ox, oy, oz)),
        sync and tostring(sync.special) or "-", sync and tostring(sync.colorful) or "-")
    end
    local remote = remoteEggs(map, city)
    local open = 0
    for _, egg in ipairs(remote.list) do if not egg.complete then open = open + 1 end end
    lines[#lines + 1] = string.format("remote eggs known=%s count=%d open=%d%s", tostring(remote.known),
      #remote.list, open, S.remoteError and (" err=" .. S.remoteError) or "")
    if S.arrivalError then lines[#lines + 1] = "last area refresh error: " .. S.arrivalError end
    for _, egg in ipairs(remote.list) do
      if not egg.complete then
        lines[#lines + 1] = string.format("  %d pos=%d active=%s %.0fm %s", egg.id, egg.posId,
          tostring(egg.active), math.sqrt(dist2(egg.x, egg.y, egg.z, ox, oy, oz)), egg.label)
      end
    end
    return table.concat(lines, "\n")
  end)
  return ok and result or ("ERR " .. clean(result))
end

-- Radar supplement beyond the server search (at most search_count results) and the streamed
-- monsters Kibo already adds: eggs = KiboEgg world-map objects + dropped egg items near the
-- player; special kibo = enemy-group objects whose synced server data marks a special type.
-- Appends {kind, oid, x, y, z, dist, label} rows to out.
function S.radarExtra(stype, origin, out)
  local ok, err = pcall(function()
    local map, city = context()
    local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
    local function push(kind, oid, x, y, z, label)
      if not (finite(x) and finite(y) and finite(z)) then return end
      local d = math.sqrt(dist2(x, y, z, origin.x, origin.y, origin.z))
      out[#out + 1] = {kind = kind, oid = oid, x = x, y = y, z = z, dist = d, label = label}
    end
    if stype == 1 or stype == 3 then
      -- The server's egg list of this cycle, refreshed by S.refreshEggs when the search starts. Static
      -- KiboEgg map objects are nests (decorative eggs) and are no longer listed; the client's own
      -- dynamic list goes stale, so it only stands in while the server list is unknown.
      local okRemote, remote = pcall(remoteEggs, map, city)
      local known = okRemote and remote.known
      for _, egg in ipairs(okRemote and remote.list or {}) do
        if not egg.complete then push(1, egg.id, egg.x, egg.y, egg.z, "奇波蛋 " .. egg.label) end
      end
      if not okRemote then S.radarExtraError = clean(remote) end
      if not known then
        local okDyn, dyn = pcall(dynamicEggs, map, city)
        for _, egg in ipairs(okDyn and dyn or {}) do
          if not egg.complete then push(1, egg.id, egg.x, egg.y, egg.z, "奇波蛋 " .. egg.label) end
        end
        if not okDyn then S.radarExtraError = clean(dyn) end
      end
      -- Live eggs nearby; mergeDedupItems folds one lying on a listed spawn position into it.
      for _, egg in ipairs(worldEggs()) do
        push(1, egg.wid, egg.x, egg.y, egg.z, "奇波蛋 " .. egg.label)
      end
    end
    if stype == 2 or stype == 3 then
      -- The game's own special kibo list (dump: SpecialMonsterHudManager.m_MainScreenTipsTargets,
      -- keyed by world-map id with the refresh position, filled by the special-monster data
      -- events). Cabbird's map scan relies on it; EnemyGroupSync of far groups stays stale.
      local listed = {}
      for _, t in ipairs(hudTargets(map, city)) do
        listed[t.id] = true
        local okSync, sync = pcall(groupSync, map, t.id)
        if not okSync then sync = nil end
        local tag = sync and specialTag(sync.special, sync.colorful) or "特殊"
        push(2, t.id, t.x, t.y, t.z, tag .. "奇波")
      end
      for _, name in ipairs(ENEMY_TYPES) do
        local okIds, ids = pcall(function()
          local enum = E[name]
          return enum ~= nil and map:GetObjectsIdByType(city, enum) or nil
        end)
        if okIds and ids then
          for i = 0, (tonumber(ids.Count) or 0) - 1 do
            pcall(function()
              local id = tonumber(ids[i]) or 0
              if id <= 0 or listed[id] or map:IsObjectComplete(id) == true then return end
              local sync = groupSync(map, id)
              local tag = sync and specialTag(sync.special, sync.colorful)
              if not tag then return end
              local x, y, z = objectPosition(map, city, id)
              listed[id] = true
              push(2, id, x, y, z, tag .. "奇波")
            end)
          end
        end
      end
      -- Specials the last teleport patrol of this map saw. A group that is streamed in again and
      -- no longer special (caught, expired) or completed is dropped.
      for id, found in pairs(S.patrolFound[city] or {}) do
        pcall(function()
          if listed[id] or map:IsObjectComplete(id) == true then return end
          local sync = groupSync(map, id)
          if sync and not specialTag(sync.special, sync.colorful) then return end
          push(2, id, found.x, found.y, found.z, found.label)
        end)
      end
    end
  end)
  if not ok then S.radarExtraError = clean(err) end
end

-- Teleport patrol (plugin radar tab): the JP server ignores spoofed position reports and keeps
-- enemy-group server data (EnemyGroupSync, special type) only for groups near the real player, so
-- the plugin teleports through coverage centres of the map's enemy groups and records the special
-- groups seen at each stop.
S.patrolFound = S.patrolFound or {}

-- "OK|x,y,z;x,y,z;..." enemy-group positions of the current map (and a fresh found list), or
-- "ERR|<message>".
function S.patrolPoints()
  local ok, result = pcall(function()
    local map, city = context()
    local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
    local out, seen = {}, {}
    for _, name in ipairs(ENEMY_TYPES) do
      pcall(function()
        local enum = E[name]
        local ids = enum ~= nil and map:GetObjectsIdByType(city, enum) or nil
        for i = 0, (ids and tonumber(ids.Count) or 0) - 1 do
          local id = tonumber(ids[i]) or 0
          if id > 0 and not seen[id] then
            seen[id] = true
            local x, y, z = objectPosition(map, city, id)
            if finite(x) and finite(y) and finite(z) and not (x == 0 and y == 0 and z == 0) then
              out[#out + 1] = string.format("%.2f,%.2f,%.2f", x, y, z)
            end
          end
        end
      end)
    end
    S.patrolFound[city] = {}
    return "OK|" .. table.concat(out, ";")
  end)
  if ok then return result end
  return "ERR|" .. clean(result)
end

-- Records the special groups the player can see now (enemy-group sync data and the game's special
-- kibo HUD). "OK|<found so far on this map>" or "ERR|<message>".
function S.patrolSnapshot()
  local ok, result = pcall(function()
    local map, city = context()
    local found = S.patrolFound[city] or {}
    S.patrolFound[city] = found
    local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
    for _, name in ipairs(ENEMY_TYPES) do
      pcall(function()
        local enum = E[name]
        local ids = enum ~= nil and map:GetObjectsIdByType(city, enum) or nil
        for i = 0, (ids and tonumber(ids.Count) or 0) - 1 do
          pcall(function()
            local id = tonumber(ids[i]) or 0
            if id <= 0 or map:IsObjectComplete(id) == true then return end
            local sync = groupSync(map, id)
            local tag = sync and specialTag(sync.special, sync.colorful)
            if not tag then return end
            local x, y, z = objectPosition(map, city, id)
            if finite(x) and finite(y) and finite(z) then
              found[id] = {x = x, y = y, z = z, label = tag .. "奇波"}
            end
          end)
        end
      end)
    end
    for _, t in ipairs(hudTargets(map, city)) do
      if not found[t.id] and finite(t.x) and finite(t.y) and finite(t.z) then
        local okSync, sync = pcall(groupSync, map, t.id)
        local tag = okSync and sync and specialTag(sync.special, sync.colorful) or "特殊"
        found[t.id] = {x = t.x, y = t.y, z = t.z, label = tag .. "奇波"}
      end
    end
    local n = 0
    for _ in pairs(found) do n = n + 1 end
    return "OK|" .. n
  end)
  if ok then return result end
  return "ERR|" .. clean(result)
end

-- Group 7 (fishing / buff / nest points): whether this client defines each object type and how
-- many the current map has. "OK|<city>|<type>:<defined 0/1>:<count>,..." or "ERR|<message>".
function S.probe()
  local ok, result = pcall(function()
    local map, city = context()
    local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
    local parts = {}
    for _, spec in ipairs(TYPES) do
      if spec[2] == 7 then
        local okEnum, enum = pcall(function() return E[spec[1]] end)
        local defined = okEnum and enum ~= nil
        local count = 0
        if defined then
          local okIds, ids = pcall(function() return map:GetObjectsIdByType(city, enum) end)
          if okIds and ids then count = tonumber(ids.Count) or 0 end
        end
        parts[#parts + 1] = spec[1] .. ":" .. (defined and 1 or 0) .. ":" .. count
      end
    end
    return "OK|" .. city .. "|" .. table.concat(parts, ",")
  end)
  if ok then return result end
  return "ERR|" .. clean(result)
end

-- Diagnostic for targets a scan misses, nearest first within radius of the player:
-- world-map objects of every EWorldObjectType (with the enemy-group special types the radar
-- would report) and every live entity with its world object type, spawner and kibo species.
function S.near(radius)
  local ok, result = pcall(function()
    local map, city = context()
    local ox, oy, oz = origin()
    local limit = (tonumber(radius) or 15)^2
    local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
    local values = CS.System.Enum.GetValues(typeof(E))
    local seen, rows = {}, {}
    local function add(x, y, z, text)
      local d = dist2(x, y, z, ox, oy, oz)
      if d <= limit then rows[#rows + 1] = {d = math.sqrt(d), text = string.format("%.1fm %s", math.sqrt(d), text)} end
    end
    for v = 0, values.Length - 1 do
      local enum = values:GetValue(v)
      local okIds, ids = pcall(function() return map:GetObjectsIdByType(city, enum) end)
      if okIds and ids then
        for i = 0, (tonumber(ids.Count) or 0) - 1 do
          local id = tonumber(ids[i]) or 0
          if id > 0 and not seen[id] then
            seen[id] = true
            local x, y, z = objectPosition(map, city, id)
            if finite(x) and finite(y) and finite(z) then
              local name = tostring(enum):gsub(":.*", "")
              local sync = ""
              local okSync, gs = pcall(groupSync, map, id)
              if okSync and gs then sync = string.format(" special=%d colorful=%d", gs.special, gs.colorful) end
              add(x, y, z, string.format("map %s %d active=%s complete=%s%s", name, id,
                tostring(map:IsObjectActive(id) == true), tostring(map:IsObjectComplete(id) == true), sync))
            end
          end
        end
      end
    end
    -- Every live entity (monsters, items, eggs, NPCs): class, world object type, spawner, ids.
    local EM = CS.Lens.Gameplay.Modules.BigWorld.EntityManager
    local all = EM.GetAllEntities()
    local typeNames = {}
    for v = 0, values.Length - 1 do
      local enum = values:GetValue(v)
      local n = int(enum)
      if n then typeNames[n] = tostring(enum):gsub(":.*", "") end
    end
    local entities = tonumber(all and all.Count) or 0
    for i = 0, entities - 1 do
      pcall(function()
        local h = all[i]
        if not (h and h:IsValid() and h.entity and h.entity.data) then return end
        local d = h.entity.data
        local p = d:GetPosition()
        local x, y, z = tonumber(p.x), tonumber(p.y), tonumber(p.z)
        if not (finite(x) and finite(y) and finite(z)) or dist2(x, y, z, ox, oy, oz) > limit then return end
        local id, config = tonumber(d.entityId) or 0, tonumber(d.configId) or 0
        local wtype, spawner, wid, name = nil, 0, 0, ""
        pcall(function() wtype = int(d.worldType) end)
        pcall(function() spawner = tonumber(d.spawnerId) or 0 end)
        pcall(function() wid = tonumber(d.worldMapId) or 0 end)
        pcall(function() name = clean(d.configName) end)
        local class = tostring(h.entity:GetType().Name)
        local text = string.format("entity %s %d config=%d", class, id, config)
        if wtype then text = text .. string.format(" world=%s", typeNames[wtype] or tostring(wtype)) end
        if spawner > 0 then text = text .. string.format(" spawner=%d", spawner) end
        if wid > 0 then text = text .. string.format(" map=%d", wid) end
        if EM.IsEntityDead(id) then text = text .. " dead" end
        local pet = class:find("Monster", 1, true) and monsterPet(d, config)
        if pet then text = text .. string.format(" pet=%d", pet) end
        if name ~= "" and name ~= "nil" then text = text .. " " .. name end
        add(x, y, z, text)
      end)
    end
    table.sort(rows, function(a, b) return a.d < b.d end)
    local okDyn, dyn = pcall(dynamicEggs, map, city)
    local lines = {string.format("city %d, %d rows, %d entities, %d live eggs, whole-map eggs %s", city, #rows, entities,
      #worldEggs(), okDyn and tostring(#dyn) or ("ERR " .. clean(dyn)))}
    for _, r in ipairs(rows) do lines[#lines + 1] = r.text end
    return table.concat(lines, "\n")
  end)
  if ok then return result end
  return "ERR|" .. clean(result)
end

-- Reflection dump of an object's instance fields and properties (public and private): name, type
-- and value, with the element count of collections. For finding data the scans do not reach.
local function describe(obj, limit)
  local out = {}
  local flags = CS.System.Reflection.BindingFlags.__CastFrom(52)  -- Instance | Public | NonPublic
  local function value(v)
    if v == nil then return "nil" end
    local okCount, count = pcall(function() return v.Count end)
    if okCount and tonumber(count) then return "Count=" .. tostring(count) end
    local okLen, len = pcall(function() return v.Length end)
    if okLen and tonumber(len) and type(v) == "userdata" then return "Length=" .. tostring(len) end
    return clean(tostring(v)):sub(1, 60)
  end
  local t = obj:GetType()
  out[#out + 1] = "type " .. tostring(t.FullName)
  pcall(function()
    local fields = t:GetFields(flags)
    for i = 0, fields.Length - 1 do
      if #out > limit then break end
      local f = fields[i]
      local okV, v = pcall(function() return f:GetValue(obj) end)
      out[#out + 1] = string.format("  field %s : %s = %s", f.Name, tostring(f.FieldType.Name), okV and value(v) or "?")
    end
  end)
  pcall(function()
    local props = t:GetProperties(flags)
    for i = 0, props.Length - 1 do
      if #out > limit then break end
      local p = props[i]
      if p:GetIndexParameters().Length == 0 then
        local okV, v = pcall(function() return p:GetValue(obj, nil) end)
        out[#out + 1] = string.format("  prop %s : %s = %s", p.Name, tostring(p.PropertyType.Name), okV and value(v) or "?")
      end
    end
  end)
  return out
end

-- Diagnostic: the world map service's members, looking for a whole-map list of dynamically
-- spawned objects (wild eggs) that GetObjectsIdByType does not index.
function S.mapFields()
  local ok, result = pcall(function()
    local map = context()
    return table.concat(describe(map, 80), "\n")
  end)
  if ok then return result end
  return "ERR|" .. clean(result)
end

-- Diagnostic: methods of the map service and its parts (ServerMap, LocalMap, MapObjectDetect,
-- MapBossRefreshInfo) whose name contains keyword (all when empty), as "Type.Name(params) -> result",
-- plus ServerMap's fields. Looks for a server query that lists remote dynamic objects by type.
function S.mapMethods(keyword)
  local ok, result = pcall(function()
    local map = context()
    local needle = string.lower(tostring(keyword or ""))
    local flags = CS.System.Reflection.BindingFlags.__CastFrom(62)  -- Instance|Static|Public|NonPublic|DeclaredOnly(2)
    local lines = {}
    local function methods(obj)
      if not obj then return end
      local t = obj:GetType()
      local list = t:GetMethods(flags)
      for i = 0, list.Length - 1 do
        local m = list[i]
        local name = tostring(m.Name)
        if needle == "" or string.find(string.lower(name), needle, 1, true) then
          local params = {}
          local ps = m:GetParameters()
          for j = 0, ps.Length - 1 do params[#params + 1] = tostring(ps[j].ParameterType.Name) end
          lines[#lines + 1] = string.format("%s.%s(%s) -> %s", tostring(t.Name), name,
            table.concat(params, ", "), tostring(m.ReturnType.Name))
        end
      end
    end
    local fieldFlags = CS.System.Reflection.BindingFlags.__CastFrom(52)
    local function member(name)
      local okF, value = pcall(function() return map:GetType():GetField(name, fieldFlags):GetValue(map) end)
      return okF and value or nil
    end
    local server = member("m_Server")
    methods(map)
    methods(server)
    methods(member("m_Local"))
    methods(member("m_MapObjectDetect"))
    methods(member("m_bossRefreshInfo"))
    if server then
      for _, l in ipairs(describe(server, 40)) do lines[#lines + 1] = l end
    end
    return table.concat(lines, "\n")
  end)
  if ok then return result end
  return "ERR|" .. clean(result)
end

-- Diagnostic for the special-kibo radar: per enemy-group type, how many objects the map index
-- lists, how many carry server data and EnemyGroupSync, how far the synced ones lie (are distant
-- groups synced at all?), and which are marked special; then the nearest group's server data.
function S.groups()
  local ok, result = pcall(function()
    local map, city = context()
    local ox, oy, oz = origin()
    local E = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
    local lines, details = {}, {}
    local nearestId, nearestD = nil, math.huge
    for _, name in ipairs(ENEMY_TYPES) do
      local total, server, synced, far, special, farthest = 0, 0, 0, 0, 0, 0
      local okIds, ids = pcall(function()
        local enum = E[name]
        return enum ~= nil and map:GetObjectsIdByType(city, enum) or nil
      end)
      for i = 0, (okIds and ids and tonumber(ids.Count) or 0) - 1 do
        pcall(function()
          local id = tonumber(ids[i]) or 0
          if id <= 0 then return end
          total = total + 1
          local x, y, z = objectPosition(map, city, id)
          local d = (finite(x) and finite(y) and finite(z)) and math.sqrt(dist2(x, y, z, ox, oy, oz)) or -1
          if map:GetServerData(id) then server = server + 1 end
          local gs = groupSync(map, id)
          if not gs then return end
          synced = synced + 1
          if d > farthest then farthest = d end
          if d > STREAM_RADIUS then far = far + 1 end
          if d >= 0 and d < nearestD then nearestId, nearestD = id, d end
          if (gs.special > 0 or gs.colorful > 0) and #details < 30 then
            special = special + 1
            details[#details + 1] = string.format("  %s %d special=%d colorful=%d %.0fm complete=%s", name, id,
              gs.special, gs.colorful, d, tostring(map:IsObjectComplete(id) == true))
          end
        end)
      end
      lines[#lines + 1] = string.format("%s: %d objects, %d server data, %d synced (%d beyond %dm, farthest %.0fm), %d special",
        name, total, server, synced, far, STREAM_RADIUS, farthest, special)
    end
    for _, d in ipairs(details) do lines[#lines + 1] = d end
    if nearestId then
      lines[#lines + 1] = string.format("nearest synced group %d (%.0fm):", nearestId, nearestD)
      local server = map:GetServerData(nearestId)
      if not server then return table.concat(lines, "\n") end
      for _, l in ipairs(describe(server, 25)) do lines[#lines + 1] = l end
      local okSync, sync = pcall(function() return server._syncData end)
      if not (okSync and sync) then
        okSync, sync = pcall(function()
          local field = server:GetType():GetField("_syncData", CS.System.Reflection.BindingFlags.__CastFrom(52))
          return field and field:GetValue(server)
        end)
      end
      if okSync and sync then
        for _, l in ipairs(describe(sync, 40)) do lines[#lines + 1] = l end
      end
    end
    return table.concat(lines, "\n")
  end)
  if ok then return result end
  return "ERR|" .. clean(result)
end

function S.reset()
  local ok, _, city = pcall(context)
  if ok and city then S.visited[city] = {} end
  return "ok"
end
