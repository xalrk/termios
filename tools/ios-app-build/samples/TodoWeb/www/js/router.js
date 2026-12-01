// Client-side routing with the History API.
const routes = new Map();

export function route(path, render) {
  routes.set(path, render);
}

export function current() {
  (routes.get(location.pathname) || routes.get('/'))();
}

export function navigate(path) {
  if (path !== location.pathname) history.pushState({}, '', path);
  current();
}

window.addEventListener('popstate', current);
