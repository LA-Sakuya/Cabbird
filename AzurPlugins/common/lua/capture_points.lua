-- Azur capture points: the monsters already loaded around the player, in the point text format of
-- capture.lua parsePoints ("name|x|y|z|object_id|source|pet|kind"). Kibo game_snapshot.cpp
-- AdvanceCreatures listed the same entities (EntityManager.GetAllMonsters, configName, negative
-- entity ids, source "live_entity"); the static spawn points come from the plugin's own catalog.
local S = rawget(_G, "__azur_capture_points")
if type(S) ~= "table" or S.ver ~= 1 then
  S = {ver = 1}
  rawset(_G, "__azur_capture_points", S)
end

local function clean(value)
  return (tostring(value or ""):gsub("[|\r\n]", " "))
end

local function finite(v)
  return type(v) == "number" and v == v and v ~= math.huge and v ~= -math.huge
end

local function int(value)
  local n = tonumber(value)
  if n then return n end
  local ok, converted = pcall(function() return CS.System.Convert.ToInt32(value) end)
  return ok and tonumber(converted) or nil
end

-- TDEnemy.petId of a monster config, cached per config id (0 when unknown).
local function monsterPet(d, config)
  S.petOf = S.petOf or {}
  local cached = config > 0 and S.petOf[config]
  if cached ~= nil and cached ~= false then return cached end
  local pet = nil
  pcall(function() pet = int(d.config.petId) end)
  if not (pet and pet > 0) and config > 0 then
    pcall(function()
      local row = CS.Azur.Gameplay.Table.TDEnemyTable.GetData(config, false)
      if row and int(row.id) == config then pet = int(row.petId) end
    end)
  end
  pet = (pet and pet > 0) and pet or 0
  if config > 0 then S.petOf[config] = pet end
  return pet
end

-- Coordinates are rounded to whole metres so a creature that only shuffles in place does not
-- change the text (the plugin re-sends the points to the state machine only when they change).
function S.live(limit)
  local ok, result = pcall(function()
    local EM = CS.Lens.Gameplay.Modules.BigWorld.EntityManager
    local all = EM.GetAllMonsters()
    local lines = {}
    local cap = tonumber(limit) or 200
    for i = 0, (tonumber(all and all.Count) or 0) - 1 do
      if #lines >= cap then break end
      pcall(function()
        local h = all[i]
        if not (h and h:IsValid() and h.entity and h.entity.data) then return end
        local d = h.entity.data
        local id = tonumber(d.entityId) or 0
        if id <= 0 or EM.IsEntityDead(id) then return end
        local name = ""
        pcall(function() name = clean(d.configName):gsub("<[^>]*>", "") end)
        if name == "" then return end
        local p = d:GetPosition()
        local x, y, z = tonumber(p.x), tonumber(p.y), tonumber(p.z)
        if not (finite(x) and finite(y) and finite(z)) then return end
        local config = tonumber(d.configId) or 0
        local pet = monsterPet(d, config)
        -- 宝箱怪 (ミミック, species 500602 / enemy 310670) is never a capture point.
        if pet == 500602 or config == 310670 or name:find("ミミック", 1, true) then return end
        lines[#lines + 1] = string.format("%s|%.0f|%.0f|%.0f|%d|live_entity|%d|", name, x, y, z, -id, pet)
      end)
    end
    return table.concat(lines, "\n")
  end)
  if ok then return result end
  return "ERR|" .. clean(result)
end

return "ok"
