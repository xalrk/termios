// Persistence in localStorage. Returns null when nothing was saved yet.
const KEY = 'todos';

export function loadTodos() {
  const raw = localStorage.getItem(KEY);
  return raw === null ? null : JSON.parse(raw);
}

export function saveTodos(todos) {
  localStorage.setItem(KEY, JSON.stringify(todos));
}
