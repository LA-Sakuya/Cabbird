
local function G(k)
  local v = rawget(_G, k)
  if v ~= nil then return v end
  local ok, res = pcall(function() return _G[k] end)
  return ok and res or nil
end
local S = rawget(_G, "__kibo_task")
if type(S) ~= "table" or S.ver ~= 3 then
  S = {ver = 3, serverside = {}}
  rawset(_G, "__kibo_task", S)
end
S.serverside = S.serverside or {}

local SERVER_SIDE = {
  TaskCondGuidedAchievementsData = "引导成就需通过对应行为触发",
}

local function targetKey(taskId, nodeId, index)
  return tostring(taskId) .. ":" .. tostring(nodeId) .. ":" .. tostring(index)
end

local function now()
  local ok, v = pcall(function() return tonumber(CS.UnityEngine.Time.realtimeSinceStartup) end)
  return ok and v or 0
end

local function mgr()
  return assert(CS.Lens.Gameplay.Modules.Azur.AzurWorld.TaskMgr, "请先进入大世界")
end

local function toInt(v, name, min)
  local n = tonumber(v)
  assert(n and n == math.floor(n) and n >= (min or 0) and n <= 2147483647,
         tostring(name or "参数") .. "无效")
  return n
end

local function serverId(v)
  assert(v ~= nil, "缺少目标标识")
  return toInt(CS.Azur.Gameplay.Task.TaskDerivedIdUtility.ToServerId(v), "serverId")
end

local function taskName(id)
  local ok, name = pcall(function()
    local gt = G("L_GameTpl")
    local t = gt and gt:getTaskTpl()
    local row = t and t:getTplById(id)
    return row and t:getName(row)
  end)
  if ok and name ~= nil and tostring(name) ~= "" then return tostring(name) end
  return "任务 " .. tostring(id)
end

local function playableHasStepRewards(pid)
  local has = false
  pcall(function()
    local tbl = CS.Azur.Gameplay.Table.TDPlayableTable
    if not (tbl and tbl.GetData) then return end
    local row = tbl.GetData(pid)
    if not row then return end
    local sr = row.stepRewards
    if sr then
      if type(sr) == "string" and sr ~= "" then has = true
      elseif type(sr) == "userdata" and tonumber(sr.Count) and tonumber(sr.Count) > 0 then has = true
      elseif type(sr) == "table" and next(sr) ~= nil then has = true end
    end
  end)
  return has
end

local function readTask(taskId, nodeId, index)
  local m = mgr()
  local out = {task_id = taskId, node_id = nodeId, index = index,
               task_finished = false, complete = false, found = false, current_node = 0}
  out.task_finished = (m:IsFinishTask(taskId) == true)
  out.current_node = tonumber(m:GetExcuteNode(taskId)) or 0
  if out.task_finished then return out end
  local infos = m:GetNodeInfoParam(taskId, nodeId)
  if not infos then return out end
  for i = 0, infos.Count - 1 do
    local x = infos[i]
    if tonumber(x.index) == index then
      out.found = true
      out.complete = (x.isComplate == true)
      out.optional = (x.isUnneed == true)
      out.condition_info_id = tostring(x.conditionInfoId)
      out.now_value = tonumber(x.nowValue) or 0
      out.max_value = tonumber(x.maxValue) or 0
      local ok, txt = pcall(function() return m:GetTaskUIModule():GetTaskNodeTargetText(x, true) end)
      out.text = ok and tostring(txt or "") or ""
    end
  end
  return out
end

local function resolve()
  local m = mgr()
  local taskId = nil
  local traced = tonumber(m:GetTraceTaskId())
  if traced and traced > 0 and not m:IsFinishTask(traced)
     and (tonumber(m:GetExcuteNode(traced)) or 0) > 0 then
    taskId = traced
  end
  if not taskId then
    local ids = m:GetTaskExecuteTaskId(false)
    local list = {}
    if ids then
      for i = 0, ids.Count - 1 do list[#list + 1] = tonumber(ids[i]) end
    end
    if #list == 0 then error("当前没有进行中的任务") end
    if #list > 1 then error("请先在游戏内追踪目标任务") end
    taskId = list[1]
  end
  taskId = toInt(taskId, "任务", 1)
  local nodeId = toInt(tonumber(m:GetExcuteNode(taskId)) or 0, "节点", 1)
  local infos = m:GetNodeInfoParam(taskId, nodeId)
  assert(infos, "当前任务目标尚未加载")
  local best, bestRank
  for i = 0, infos.Count - 1 do
    local t = infos[i]
    local idx = tonumber(t.index)
    local rank = (t.isComplate and 2 or 0) + (t.isUnneed and 1 or 0)
    if best == nil or rank < bestRank or (rank == bestRank and idx < best) then
      best, bestRank = idx, rank
    end
  end
  assert(best ~= nil, "当前节点没有可执行目标")
  return {task_id = taskId, node_id = nodeId, index = best, name = taskName(taskId)}
end

local function createdNpcId(c)
  if c.isNowCreate then
    return serverId(assert(c.npcData, "缺少目标数据").createNpcId)
  end
  return serverId(c.createNpcId)
end

local SKIP_FIELD = {
  dataType = true, conditionInfoId = true, mapData = true, mapDatas = true,
  unneedCompleted = true, hideOptional = true, useMultiData = true, mergeTarget = true,
}

local function autoArg(c)
  local picked
  pcall(function()
    local fields = c:GetType():GetFields(52)
    for i = 0, fields.Length - 1 do
      local f = fields[i]
      local nm = tostring(f.Name):gsub("^<(.-)>k__BackingField$", "%1")
      if not SKIP_FIELD[nm] and picked == nil then
        local ok, v = pcall(function() return f:GetValue(c) end)
        if ok and type(v) == "number" and v == math.floor(v)
           and v >= -2147483648 and v <= 2147483647 and v ~= 0 then
          picked = v
        end
      end
    end
  end)
  return picked
end

local function requestFor(c, typeName, taskId)
  local eventId = toInt(c.conditionId, "conditionId")
  local method, arg, count = "ReqDoTaskIndexStep", nil, nil

  if typeName == "TaskCondEntityStatusData" then
    local desired = toInt(c.status, "status")
    if desired ~= 1 then return nil, "该交互目标需手动完成" end
    return {method = "MapService.TryInteractObject",
            event_id = eventId, scene_id = toInt(c.sceneId, "sceneId"),
            object_id = toInt(c.npcId, "objectId", 1)}
  elseif typeName == "TaskCondCompletePlayableData" then
    local pid = tonumber(c.playableId) or 0
    if pid <= 0 then return nil, "该玩法目标需手动完成" end
    if playableHasStepRewards(pid) then
      return nil, "含关键奖励玩法，请手动完成防卡档"
    end
    arg = toInt(pid, "playableId", 1)
  elseif typeName == "TaskCondInterimBattleData" then
    method, arg = "ReqDoTaskStep", 0
  elseif typeName == "TaskCondOpenPageData" then
    method, arg = "ReqDoTaskStep", taskId
  elseif typeName == "TaskCondActiveNPCTriggerData"
      or typeName == "TaskCondActiveSpecialNPCTriggerData" then
    arg = createdNpcId(c)
  elseif typeName == "TaskCondNPCTriggerData" then
    arg = c.npcId
  elseif typeName == "TaskCondAreaTriggerData" then
    arg = c.createNpcId
  elseif typeName == "TaskCondEnemiesGroupData" then
    arg = serverId(c.createNpcId)
  elseif typeName == "TaskCondInSceneData" then
    arg = c.sceneId
  elseif typeName == "TaskCondPlayableIsFinishData"
      or typeName == "TaskCondPlayableStepData" then
    local pid = tonumber(c.playableID) or 0
    if pid > 0 and playableHasStepRewards(pid) then
      return nil, "含关键奖励玩法，请手动完成防卡档"
    end
    arg = c.playableID
  elseif typeName == "TaskCondScanCountData" then
    arg = 0
  elseif typeName == "TaskCondPackageDownloadCompleteData" then
    arg = -1
  elseif typeName == "TaskCondSignalReceiverData" then
    arg = c.signalType
  elseif typeName == "TaskCondWorldUnitVirtualStateData" then
    local npcId = toInt(c.createNpcId, "createNpcId")
    arg = (npcId > 0) and npcId or c.worldMapId
  elseif typeName == "TaskCondUseItemData" then
    arg = toInt(c.itemId, "itemId", 1)
  elseif typeName == "TaskCondPetLevelData" then
    arg = toInt(c.petId, "petId", 1)
  elseif typeName == "TaskCondCreatPlayerData" then
    arg = toInt(c.saveData, "saveData")
  elseif typeName == "TaskCondPhotoSceneData" then
    method, count = "ReqDoTaskIndexStepCount", 1
  else
    local picked = autoArg(c)
    if picked == nil then return nil, "该目标暂不支持自动完成，请手动操作" end
    arg = picked
  end

  return {method = method, event_id = eventId,
          arg = (arg ~= nil) and toInt(arg, "arg", -2147483648) or nil,
          count = count}
end

local function prepareEntityStatus(req)
  local world = CS.Lens.Gameplay.Modules.Azur.AzurWorld
  assert(world and world.Instance, "大世界未就绪")
  assert(tonumber(world.Instance.CurWorldId) == req.scene_id, "目标不在当前场景")
  local map = assert(world.service and world.service.map, "地图服务未就绪")
  if map:IsObjectComplete(req.object_id) then return map, true end
  local unit = assert(world.WorldMapMgr:GetWorldMapUnit(req.object_id),
                      "请先瞬移到任务目标附近再完成")
  local objectType = tostring(unit.ObjectType)
  assert(objectType:match("^Chest"), "该目标需手动交互")
  assert(map:IsObjectActive(req.object_id), "任务宝箱尚未激活")
  return map, false
end

local VEIN_TYPES = {
  { name = "STP", num = 24 },
  { name = "TransferPointSmall", num = 21 },
  { name = "TransferPointSecondary", num = 22 },
}

local function looksLikeVein(text)
  if type(text) ~= "string" then return false end
  return (text:find("星脉") or text:find("传送") or text:find("锚点") or text:find("激活")) ~= nil
end

local function veinCandidateList()
  local world = CS.Lens.Gameplay.Modules.Azur.AzurWorld
  assert(world and world.Instance and world.service and world.service.map, "大世界未就绪")
  local city = tonumber(world.Instance.CurWorldId) or 0
  assert(city > 0, "当前不在大世界")
  local map = world.service.map
  local enum = CS.Lens.Gameplay.Modules.Azur.EWorldObjectType
  local tableApi = G("C_TDWorldmapTable") or CS.Azur.Gameplay.Table.TDWorldmapTable
  local origin
  pcall(function()
    local h = CS.Lens.Gameplay.Modules.BigWorld.EntityManager.ControllingHeroEntity
    origin = h and h.entity and h.entity.data and h.entity.data:GetPosition()
  end)

  local out, seen = {}, {}
  local sceneStore = G("L_SceneStore")
  for _, vt in ipairs(VEIN_TYPES) do
    pcall(function()
      local otype = (enum and enum[vt.name]) or vt.num
      local ids = map:GetObjectsIdByType(city, otype)
      for i = 0, (tonumber(ids.Count) or 0) - 1 do
        local id = tonumber(ids[i])
        if id and id > 0 and not seen[id] then
          seen[id] = true
          local unlocked = false
          if map:IsObjectComplete(id) then unlocked = true end
          local sd = map:GetServerData(id)
          if sd and sd.complete == true then unlocked = true end
          pcall(function()
            if sceneStore and sceneStore.getPointIsUnlock
               and sceneStore:getPointIsUnlock(id) then unlocked = true end
          end)
          if not unlocked then
            local pos
            pcall(function()
              local row = tableApi and tableApi.GetData(id, city)
              pos = row and row.Position
            end)
            if pos then
              local d2 = 0
              if origin then
                d2 = (tonumber(pos.x) - origin.x) ^ 2 + (tonumber(pos.y) - origin.y) ^ 2
                     + (tonumber(pos.z) - origin.z) ^ 2
              end
              out[#out + 1] = {id = id, x = tonumber(pos.x), y = tonumber(pos.y), z = tonumber(pos.z), d2 = d2}
            end
          end
        end
      end
    end)
  end
  table.sort(out, function(a, b) return a.d2 < b.d2 end)
  return out, city, map, world
end

local function veinMoveTo(world, node)
  local hero = CS.Lens.Gameplay.Modules.BigWorld.EntityManager.ControllingHeroEntity
  assert(hero and hero:IsValid() and hero.entity and hero.entity.data, "角色未就绪")
  local dest = CS.UnityEngine.Vector3(node.x + 1.2, node.y + 0.6, node.z + 1.2)
  hero.entity:SetPosition(dest, true)
  pcall(function()
    local ctrl = world.playerMgr and world.playerMgr.myPlayerData
                 and world.playerMgr.myPlayerData:GetPlayerMainControl(false)
    if ctrl and ctrl:IsValid() and ctrl.entity and ctrl.entity ~= hero.entity then
      ctrl.entity:SetPosition(dest, true)
    end
  end)
end

local function veinDiscover(node)
  pcall(function()
    local net = G("L_Net")
    if net then
      local mg = G("MsgGenCode")
      local code = (mg and mg.CSProtoWorldObjDiscovery) or 9137
      net:sendMessage(code, { u32s = { node.id } })
    end
  end)
end

local function veinInteract(map, node)
  pcall(function()
    map:TryInteractObject(node.id, 0, false,
      CS.Protocal.Cs.WorldObjInteractType.InteractNormal, false,
      function() end, 0, 0, nil, 0, 0)
  end)
end

function S.begin()
  S.reset()
  local epoch = S.epoch
  local okAll, ret = pcall(function()
    local ctx = resolve()
    local m = mgr()
    local p0 = readTask(ctx.task_id, ctx.node_id, ctx.index)
    if p0.task_finished then return "DONE|当前追踪任务已完成" end

    local metadata = assert(m:TryGetLoadedTaskMetadata(ctx.task_id), "任务数据尚未加载")
    local node = assert(CS.Azur.Gameplay.Task.TaskHelper.GetTaskBaseNodeData(metadata, ctx.node_id),
                        "任务节点不可用")
    local list = assert(node.conditionList, "当前节点需对话或手动推进")

    local order = {}
    local infos = m:GetNodeInfoParam(ctx.task_id, ctx.node_id)
    if infos then
      for i = 0, infos.Count - 1 do
        local t = infos[i]
        order[#order + 1] = {index = tonumber(t.index),
                             optional = (t.isUnneed == true),
                             done = (t.isComplate == true)}
      end
      table.sort(order, function(a, b)
        if a.done ~= b.done then return not a.done end
        if a.optional ~= b.optional then return not a.optional end
        return a.index < b.index
      end)
    else
      order[1] = {index = ctx.index, optional = false, done = false}
    end

    local lastReason = nil
    for _, cand in ipairs(order) do
      if not cand.done then
        local p = readTask(ctx.task_id, ctx.node_id, cand.index)
        if not p.complete then
          local selected
          for i = 0, list.Count - 1 do
            if tonumber(list[i].index) == cand.index then selected = list[i] end
          end
          if selected then
            local typeName = tostring(selected:GetType().FullName):match("([^.]+)$")
            local key = targetKey(ctx.task_id, ctx.node_id, cand.index)
            local ss = SERVER_SIDE[typeName] or (S.serverside[key] and "由服务端判定，请手动完成") or nil
            local req, reason = nil, nil
            if ss then
              if looksLikeVein(p.text) and S.vein == nil then
                local vlist, city, map, world
                local okv = pcall(function() vlist, city, map, world = veinCandidateList() end)
                if okv and vlist and #vlist > 0 then
                  S.task_id, S.node_id, S.index = ctx.task_id, ctx.node_id, cand.index
                  S.name = ctx.name
                  S.vein = {list = vlist, i = 1, sent2 = false, deadline = now() + 1.0,
                            map = map, world = world, city = city}
                  S.req = {method = "Vein"}
                  S.sent_at = now()
                  veinMoveTo(world, vlist[1])
                  veinDiscover(vlist[1])
                  return "VEIN|激活星脉 1/" .. tostring(#vlist)
                end
                reason = "当前场景没有未解锁星脉节点"
              else
                reason = ss
              end
            else
              req, reason = requestFor(selected, typeName, ctx.task_id)
            end

            local cfgOk = (not p.condition_info_id)
                          or (tostring(selected.conditionInfoId) == p.condition_info_id)
            if req and cfgOk then
              S.task_id, S.node_id, S.index = ctx.task_id, ctx.node_id, cand.index
              S.name = ctx.name
              S.req, S.sent_at = req, now()

              local function onReply(code)
                if S.epoch ~= epoch or S.req ~= req then return end
                S.reply = {code = tonumber(code) or -1, at = now()}
              end

              if req.method == "MapService.TryInteractObject" then
                local map, complete = prepareEntityStatus(req)
                if complete then return "DONE|目标已完成" end
                map:TryInteractObject(req.object_id, 0, false,
                  CS.Protocal.Cs.WorldObjInteractType.InteractNormal, false,
                  function(code, data) onReply(code) end, 0, 0, nil, 0, 0)
              else
                local UI = CS.Lens.Gameplay.UI
                local store = assert(xlua.get_generic_method(UI.StoreManager, "GetStore")(UI.TaskStore)(),
                                     "任务服务未就绪")
                if req.method == "ReqDoTaskStep" then
                  store:ReqDoTaskStep(req.event_id, req.arg, ctx.task_id, onReply)
                elseif req.method == "ReqDoTaskIndexStepCount" then
                  store:ReqDoTaskIndexStepCount(req.event_id, ctx.task_id, ctx.node_id, cand.index,
                                                req.count, onReply)
                else
                  store:ReqDoTaskIndexStep(req.event_id, req.arg, ctx.task_id, ctx.node_id,
                                           cand.index, onReply)
                end
              end
              return "SENT|" .. tostring(ctx.name)
            else
              lastReason = reason or "该目标需手动完成"
            end
          end
        end
      end
    end
    if not lastReason then return "DONE|当前节点目标已完成" end
    return "SKIP|" .. tostring(lastReason)
  end)
  if okAll then return ret end
  local msg = tostring(ret or "操作失败"):gsub("^.-:%d+:%s*", "")
  return "ERR|" .. msg
end

function S.poll()
  local okAll, ret = pcall(function()
    if type(S.vein) == "table" then
      local v = S.vein
      local t = now()
      local node = v.list[v.i]
      if t >= v.deadline then
        if not v.sent2 then
          veinDiscover(node)
          veinInteract(v.map, node)
          v.sent2 = true
          v.deadline = t + 0.6
          return "VEIN|激活星脉 " .. tostring(v.i) .. "/" .. tostring(#v.list)
        end
        v.i = v.i + 1
        v.sent2 = false
        if v.i > #v.list then
          S.vein = nil; S.req = nil
          local ok, p = pcall(readTask, S.task_id, S.node_id, S.index)
          if ok and (p.task_finished or p.complete) then return "DONE|星脉已激活，目标完成" end
          return "SKIP|当前场景星脉已处理，请检查任务目标"
        end
        veinMoveTo(v.world, v.list[v.i])
        veinDiscover(v.list[v.i])
        v.deadline = t + 1.0
        return "VEIN|激活星脉 " .. tostring(v.i) .. "/" .. tostring(#v.list)
      end
      local active = false
      pcall(function() active = v.map:IsObjectActive(node.id) end)
      if active and not v.sent2 then
        veinDiscover(node)
        veinInteract(v.map, node)
        v.sent2 = true
        v.deadline = t + 0.5
      end
      return "VEIN|激活星脉 " .. tostring(v.i) .. "/" .. tostring(#v.list)
    end

    if type(S.req) ~= "table" then return "ERR|当前无进行中的任务请求" end
    if S.reply then
      local code = tonumber(S.reply.code) or -1
      if code ~= 0 then
        if code == 14090 and S.task_id then
          S.serverside[targetKey(S.task_id, S.node_id, S.index)] = true
          S.req = nil
          return "SKIP|该目标由服务端判定，请手动完成"
        end
        S.req = nil
        return "ERR|服务端未接受当前步骤，请手动完成"
      end
    end
    local ok, p = pcall(readTask, S.task_id, S.node_id, S.index)
    if not ok then return "PENDING" end
    if p.task_finished then S.req = nil; return "DONE|追踪任务已完成" end
    if p.complete then S.req = nil; return "DONE|当前目标已完成" end
    if p.current_node ~= S.node_id then S.req = nil; return "NODE|已推进到下一节点" end
    return "PENDING"
  end)
  if okAll then return ret end
  S.reset()
  return "ERR|任务推进异常，已停止"
end

function S.reset()
  S.epoch = (S.epoch or 0) + 1
  S.reply, S.req, S.sent_at, S.vein = nil, nil, 0, nil
  S.running, S.progress_at, S.progress_key, S.world_id = false, nil, nil, nil
  return "ok"
end

-- Reconstructed menu/scheduler integration. begin/poll above remain the
-- recovered request API; one click advances at most one target, then stops.
local function currentWorldId()
  local ok, id = pcall(function()
    return tonumber(CS.Lens.Gameplay.Modules.Azur.AzurWorld.Instance.CurWorldId)
  end)
  return ok and id or nil
end

function S.start()
  if S.running then return "PENDING" end
  local result = S.begin()
  if type(result) == "string" and (result:sub(1, 5) == "SENT|" or result:sub(1, 5) == "VEIN|") then
    S.running, S.progress_at, S.world_id = true, now(), currentWorldId()
    S.progress_key = S.vein and S.vein.i or 0
  else
    S.reset()
  end
  return result
end

function S.tick()
  if not S.running then return "idle" end
  if S.world_id and currentWorldId() ~= S.world_id then
    S.reset()
    return "ERR|场景已切换，任务请求已停止"
  end
  local progress = S.vein and S.vein.i or 0
  if progress ~= S.progress_key then S.progress_key, S.progress_at = progress, now() end
  if now() - (S.progress_at or 0) >= 30 then
    S.reset()
    return "ERR|等待任务状态超时，请检查游戏内目标"
  end
  local result = S.poll()
  if result ~= "PENDING" and not (type(result) == "string" and result:sub(1, 5) == "VEIN|") then S.reset() end
  return result
end

function S.findPos()
  local okAll, ret = pcall(function()
    local m = mgr()
    local world = CS.Lens.Gameplay.Modules.Azur.AzurWorld
    local city = (world and world.Instance and tonumber(world.Instance.CurWorldId)) or 0
    local tid = tonumber(m:GetTraceTaskId()) or 0
    if tid <= 0 then
      local ids = m:GetTaskExecuteTaskId(false)
      if ids and (tonumber(ids.Count) or 0) > 0 then tid = tonumber(ids[0]) or 0 end
    end
    if tid <= 0 then return "NONE" end
    local nid = tonumber(m:GetExcuteNode(tid)) or 0

    local function validP(x, y, z)
      x, y, z = tonumber(x), tonumber(y), tonumber(z)
      if not (x and y and z) then return false end
      if x ~= x or y ~= y or z ~= z then return false end
      if math.abs(x) > 1e6 or math.abs(y) > 1e6 or math.abs(z) > 1e6 then return false end
      return (x * x + y * y + z * z) > 0.0001
    end
    local function tryTrace(tr)
      if not tr then return nil end
      local ok, x, y, z
      pcall(function() ok, x, y, z = tr:TryGetPositionLua(false) end)
      if ok and validP(x, y, z) then return x, y, z end
      return nil
    end

    if nid > 0 then
      local idxs, seenIdx = {}, {}
      local infos = m:GetNodeInfoParam(tid, nid)
      if infos then
        for pass = 1, 2 do
          for i = 0, (tonumber(infos.Count) or 0) - 1 do
            local t = infos[i]
            local ix = tonumber(t.index)
            if ix and not seenIdx[ix] and ((pass == 1 and not t.isComplate) or pass == 2) then
              seenIdx[ix] = true; idxs[#idxs + 1] = ix
            end
          end
        end
      end
      if not seenIdx[0] then idxs[#idxs + 1] = 0 end
      for _, ix in ipairs(idxs) do
        local tr, owned = nil, false
        pcall(function() tr = m:GetTaskTraceInfo(tid, nid, ix) end)
        if not tr then
          owned = true
          pcall(function() tr = m:GetTraceInfo(tid, nid, ix) end)
        end
        local x, y, z = tryTrace(tr)
        if owned and tr then pcall(function() m:ReleaseTraceInfo(tr) end) end
        if x then return string.format("OK|%.3f|%.3f|%.3f", x, y, z) end
      end
    end

    local allTr = nil
    pcall(function() allTr = m:GetTaskTraceInfos(tid) end)
    if allTr then
      for i = 0, (tonumber(allTr.Count) or 0) - 1 do
        local x, y, z = tryTrace(allTr[i])
        if x then return string.format("OK|%.3f|%.3f|%.3f", x, y, z) end
      end
    end

    if nid > 0 and city > 0 then
      local meta = m:TryGetLoadedTaskMetadata(tid)
      local node = meta and CS.Azur.Gameplay.Task.TaskHelper.GetTaskBaseNodeData(meta, nid)
      local clist = node and node.conditionList
      local tbl = G("C_TDWorldmapTable") or CS.Azur.Gameplay.Table.TDWorldmapTable
      local function posFromId(objId)
        objId = tonumber(objId) or 0
        if objId <= 0 or not (tbl and tbl.GetData) then return nil end
        local okR, row = pcall(function() return tbl.GetData(objId, city) end)
        local p = okR and row and row.Position
        if p and validP(p.x, p.y, p.z) then return p.x, p.y, p.z end
        return nil
      end
      local function posFromMapData(md)
        if not md then return nil end
        local tp = md.targetPos
        if tp and validP(tp.x, tp.y, tp.z) then return tp.x, tp.y, tp.z end
        local x, y, z = posFromId(md.targetId)
        if x then return x, y, z end
        return nil
      end
      if clist then
        for i = 0, (tonumber(clist.Count) or 0) - 1 do
          local c = clist[i]
          if c then
            local x, y, z
            pcall(function() x, y, z = posFromMapData(c.mapData) end)
            if x then return string.format("OK|%.3f|%.3f|%.3f", x, y, z) end
            pcall(function()
              local mds = c.mapDatas
              if mds and tonumber(mds.Count) then
                for j = 0, mds.Count - 1 do
                  x, y, z = posFromMapData(mds[j])
                  if x then break end
                end
              end
            end)
            if x then return string.format("OK|%.3f|%.3f|%.3f", x, y, z) end
            pcall(function() x, y, z = posFromId(c.worldMapId) end)
            if x then return string.format("OK|%.3f|%.3f|%.3f", x, y, z) end
            pcall(function() x, y, z = posFromId(c.npcId) end)
            if x then return string.format("OK|%.3f|%.3f|%.3f", x, y, z) end
          end
        end
      end
    end
    return "NONE"
  end)
  return okAll and ret or "NONE"
end

local function safeNumField(obj, key)
  if not obj then return 0 end
  local ok, v = pcall(function() return tonumber(obj[key]) end)
  return (ok and v) or 0
end

local function respawnSceneObj(dm, map, city, objId)
  if not objId or objId <= 0 then return end
  pcall(function()
    if map then
      local sd = map:GetServerData(objId)
      if sd then
        sd.complete = false
        sd.active = true
        if sd.stateData then
          sd.stateData.step = 0
          sd.stateData.complete = false
        end
      end
    end
    if dm then
      pcall(function() dm:CreateWorldObject(objId) end)
      pcall(function() dm:RefreshWorldObjectStatus(objId) end)
    end
    local tbl = G("C_TDWorldmapTable") or CS.Azur.Gameplay.Table.TDWorldmapTable
    local okR, row = pcall(function() return tbl and tbl.GetData(objId, city) end)
    local rpos = okR and row and row.Position
    if not rpos then
      pcall(function()
        local em = CS.Lens.Gameplay.Modules.BigWorld.EntityManager
        local h = em and em.GetMainPlayer()
        local rt = h and h.entity and h.entity.relativeTransform
        if rt then rpos = rt.worldPosition end
      end)
    end
    local net = G("L_Net")
    if net and CS.ProtoHelper and rpos then
      local v3 = CS.UnityEngine.Vector3(tonumber(rpos.x) or 0, tonumber(rpos.y) or 0, tonumber(rpos.z) or 0)
      local sp = CS.ProtoHelper.ToServerPos(v3)
      net:sendMessage(9133, { objs = {{
        obj = { obj_id = objId, state_data = { step = 0, complete = false, cur_hp = 100 } },
        pos = { x = tonumber(sp.x), y = tonumber(sp.y), z = tonumber(sp.z) },
        interact_type = 0, tool_type = 0, tool_cfg_id = 0
      }}})
    end
  end)
end

function S.rescue()
  local okAll, ret = pcall(function()
    local m = mgr()
    local UI = CS.Lens.Gameplay.UI
    local store = assert(xlua.get_generic_method(UI.StoreManager, "GetStore")(UI.TaskStore)(),
                         "任务服务未就绪")
    local world = CS.Lens.Gameplay.Modules.Azur.AzurWorld
    local map = world and world.service and world.service.map
    local dm = world and world.DungeonMgr
    local city = tonumber(world and world.Instance and world.Instance.CurWorldId) or 0
    local inDungeon = city > 1000
    if not inDungeon and dm then
      local okD, isD = pcall(function() return dm:CheckIsDungeonScene() == true end)
      if okD and isD then inDungeon = true end
    end

    -- 1) Official TaskMgr / DungeonMgr / PlayableUnitMgr recovery sequence
    pcall(function() m:SetVisibleAllTaskObjects(true) end)
    pcall(function() m:ResetTaskObjectTrackingForRecovery() end)
    pcall(function() m:ForceTaskObjectReadyRefreshCheck(true, true) end)
    pcall(function() m:ForceReconnectTaskCheck(true, true) end)
    pcall(function() m:RestoreTaskExecutionAfterRecovery() end)
    pcall(function() m:SetTaskToRefresh() end)
    pcall(function() if dm then dm:OnRefreshReconnect() end end)
    pcall(function()
      if world and world.PlayableUnitMgr then world.PlayableUnitMgr:RefreshWorldMapEntity() end
    end)

    -- 2) Collect active candidate tasks
    local cands, seen = {}, {}
    local function addTask(tid)
      tid = tonumber(tid) or 0
      if tid > 0 and not seen[tid] and not m:IsFinishTask(tid)
         and (tonumber(m:GetExcuteNode(tid)) or 0) > 0 then
        seen[tid] = true
        cands[#cands + 1] = tid
      end
    end
    pcall(function() if dm then addTask(dm:GetCurrentDungeonTaskId()) end end)
    if city > 0 then
      pcall(function()
        local sl = m:GetTaskTraceInfosBySceneId(city)
        for i = 0, (sl and tonumber(sl.Count) or 0) - 1 do addTask(sl[i] and sl[i].taskId) end
      end)
    end
    if inDungeon then
      pcall(function()
        local dl = m:GetCurTaskIdsByType(11)
        for i = 0, (dl and tonumber(dl.Count) or 0) - 1 do addTask(dl[i]) end
      end)
    end
    pcall(function()
      local hud = m:GetShowTraceTaskHudList()
      for i = 0, (hud and tonumber(hud.Count) or 0) - 1 do addTask(hud[i]) end
    end)
    addTask(m:GetTraceTaskId())
    if #cands == 0 then
      pcall(function()
        local all = m:GetTaskExecuteTaskId(false)
        for i = 0, (all and tonumber(all.Count) or 0) - 1 do addTask(all[i]) end
      end)
    end

    if #cands == 0 then
      return "OK|已刷新场景任务物件与追踪状态"
    end

    local rescued, respawned, stepped = 0, 0, 0
    local net = G("L_Net")
    for _, tid in ipairs(cands) do
      local nid = tonumber(m:GetExcuteNode(tid)) or 0
      local okM, meta = pcall(function() return m:TryGetLoadedTaskMetadata(tid) end)
      local okN, node = pcall(function()
        return okM and meta and CS.Azur.Gameplay.Task.TaskHelper.GetTaskBaseNodeData(meta, nid)
      end)
      if okN and node and node.conditionList then
        local clist = node.conditionList
        local onlyOuter = inDungeon and (tonumber(clist.Count) or 0) > 0
        if onlyOuter then
          for i = 0, tonumber(clist.Count) - 1 do
            local tn = tostring(clist[i]:GetType().FullName):match("([^.]+)$") or ""
            if tn ~= "TaskCondDungeonData" then onlyOuter = false; break end
          end
        end
        if not onlyOuter then
          rescued = rescued + 1
          pcall(function()
            if node.beforActionList and (tonumber(node.beforActionList.Count) or 0) > 0
               and not store:GetTaskNodeBeforIsFinish(tid, nid) then
              store:ReqTaskClientBeforeSave(tid, nid, function() end)
            end
            if node.mapDataList then
              for i = 0, (tonumber(node.mapDataList.Count) or 0) - 1 do
                local oid = safeNumField(node.mapDataList[i], "targetId")
                if oid > 0 then respawnSceneObj(dm, map, city, oid); respawned = respawned + 1 end
              end
            end
          end)
          local condIdxs = {}
          for i = 0, (tonumber(clist.Count) or 0) - 1 do
            local c = clist[i]
            local idx = tonumber(c.index) or i
            condIdxs[#condIdxs + 1] = idx
            local typeName = tostring(c:GetType().FullName):match("([^.]+)$") or ""
            local oid = safeNumField(c, "npcId")
            if oid <= 0 then oid = safeNumField(c, "worldMapId") end
            if oid <= 0 then oid = safeNumField(c, "createNpcId") end
            if oid > 0 then respawnSceneObj(dm, map, city, oid); respawned = respawned + 1 end

            local key = targetKey(tid, nid, idx)
            if not SERVER_SIDE[typeName] and not S.serverside[key] then
              local req = requestFor(c, typeName, tid)
              if req then
                if req.method == "MapService.TryInteractObject" then
                  pcall(function()
                    local mm, comp = prepareEntityStatus(req)
                    if mm and not comp then
                      mm:TryInteractObject(req.object_id, 0, false,
                        CS.Protocal.Cs.WorldObjInteractType.InteractNormal, false,
                        function() end, 0, 0, nil, 0, 0)
                    end
                  end)
                  pcall(function() store:ReqDoTaskIndexStep(req.event_id, req.object_id, tid, nid, idx, function() end) end)
                  stepped = stepped + 1
                elseif req.method == "ReqDoTaskStep" then
                  pcall(function() store:ReqDoTaskStep(req.event_id, req.arg or 0, tid, function() end) end)
                  stepped = stepped + 1
                elseif req.method == "ReqDoTaskIndexStepCount" then
                  pcall(function() store:ReqDoTaskIndexStepCount(req.event_id, tid, nid, idx, req.count or 1, function() end) end)
                  stepped = stepped + 1
                else
                  pcall(function() store:ReqDoTaskIndexStep(req.event_id, req.arg or 0, tid, nid, idx, function() end) end)
                  stepped = stepped + 1
                end
              end
            end
          end
          pcall(function()
            if node.taskCondAfterActionList and (tonumber(node.taskCondAfterActionList.Count) or 0) > 0 and net then
              net:sendMessage(9863, { task_id = tid, node_id = nid, indexes = condIdxs })
            end
            if node.afterActionList and (tonumber(node.afterActionList.Count) or 0) > 0
               and tonumber(m:GetExcuteNode(tid)) == nid then
              store:ReqTaskClientAfterSave(tid, nid, function() end)
            end
          end)
          if inDungeon and rescued >= 1 then break end
        end
      end
    end
    return string.format("OK|自救完成：刷新 %d 个任务、重建 %d 个物件、补推 %d 步", rescued, respawned, stepped)
  end)
  if okAll then return ret end
  local msg = tostring(ret or "自救失败"):gsub("^.-:%d+:%s*", "")
  return "ERR|" .. msg
end

S.stop = S.reset

return rawget(_G, "__kibo_task") and "ok" or "fail"
