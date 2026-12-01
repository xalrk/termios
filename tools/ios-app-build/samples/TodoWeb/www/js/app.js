// A small to-do list: ES modules, fetch() of a bundled JSON file,
// localStorage persistence and two client-side routes.
import { loadTodos, saveTodos } from './store.js';
import { route, navigate, current } from './router.js';

const view = document.getElementById('view');
let todos = [];

function addTodo(text) {
  todos.push({ text, done: false });
  saveTodos(todos);
}

function renderList() {
  document.title = `Todo (${todos.length})`;
  view.innerHTML = `
    <form id="add"><input type="text" id="text" placeholder="New item" autocomplete="off"><button>Add</button></form>
    <ul id="items"></ul>`;
  const list = view.querySelector('#items');
  todos.forEach((todo, index) => {
    const item = document.createElement('li');
    item.className = todo.done ? 'done' : '';
    item.innerHTML = `<input type="checkbox" ${todo.done ? 'checked' : ''}><span></span><button aria-label="Delete">✕</button>`;
    item.querySelector('span').textContent = todo.text;
    item.querySelector('input').addEventListener('change', () => {
      todo.done = !todo.done;
      saveTodos(todos);
      window.TermiOS?.haptic('light');
      renderList();
    });
    item.querySelector('button').addEventListener('click', () => {
      todos.splice(index, 1);
      saveTodos(todos);
      renderList();
    });
    list.append(item);
  });
  view.querySelector('#add').addEventListener('submit', (event) => {
    event.preventDefault();
    const input = view.querySelector('#text');
    if (input.value.trim()) addTodo(input.value.trim());
    renderList();
  });
}

function renderAbout() {
  document.title = 'About';
  view.innerHTML = `<p>A bundled single-page app served from <code>${location.origin}</code>.</p>
    <p>${todos.length} items are saved in this app's local storage.</p>`;
}

// Runs only when the app was launched with -webapp-test (CI): checks the
// features above and reports them through the test-only bridge.
async function selfTest() {
  const test = window.webkit?.messageHandlers?.test;
  if (!test) return;
  const report = (line) => test.postMessage(line);
  if (!sessionStorage.getItem('phase')) {
    const launches = Number(localStorage.getItem('launches') || 0) + 1;
    localStorage.setItem('launches', String(launches));
    addTodo(`Added on launch ${launches}`);
    sessionStorage.setItem('phase', 'reloaded');
    // Reload on a client-side route: the app must answer /about with index.html.
    history.pushState({}, '', '/about');
    location.reload();
    return;
  }
  report(`launches=${localStorage.getItem('launches')}`);
  report(`route=${location.pathname} ${document.title}`);
  report('modules=ok');
  const seed = await fetch('/data/seed.json').then((response) => response.json());
  report(`fetch=${seed.todos.length}`);
  try {
    await import('https://example.com/remote.js');
    report('remote=loaded');
  } catch {
    report('remote=blocked');
  }
  window.TermiOS.haptic('light');
  navigate('/');
  report(`todos=${todos.length} title=${document.title}`);
}

async function init() {
  todos = loadTodos();
  if (todos === null) {
    const seed = await fetch('/data/seed.json').then((response) => response.json());
    todos = seed.todos;
    saveTodos(todos);
  }
  route('/', renderList);
  route('/about', renderAbout);
  document.addEventListener('click', (event) => {
    const link = event.target.closest('a[data-route]');
    if (link) {
      event.preventDefault();
      navigate(link.getAttribute('href'));
    }
  });
  current();
  await selfTest();
}

init();
