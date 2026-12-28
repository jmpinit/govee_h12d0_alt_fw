-- Work too long for one callback. Each callback on the lamp has a 10 ms
-- budget, and the collector can take about 5 ms of it, so a program keeps its
-- own work per callback to a few milliseconds
-- (docs/lua-programs.md#cost-on-the-lamp). A task runs a function as a
-- coroutine; each tasks.pause() ends the current callback, and the task
-- resumes in a fresh one (a fresh budget) straight after.
--
--   local job = tasks.run(function()
--     for i = 1, 60 do heavy(i); if i % 10 == 0 then tasks.pause() end end
--   end)
--   job.cancel()

local M = {}

function M.run(fn)
  local task = {}
  local co = coroutine.create(fn)
  local function step()
    task.timer = nil
    if task.cancelled then return end
    local ok, err = coroutine.resume(co)
    if not ok then error(err, 0) end
    if coroutine.status(co) ~= "dead" and not task.cancelled then
      task.timer = after(0, step)
    else
      task.done = true
    end
  end
  function task.cancel()
    task.cancelled = true
    if task.timer then cancel(task.timer) end
    task.timer = nil
  end
  task.timer = after(0, step)
  return task
end

M.pause = coroutine.yield

return M
