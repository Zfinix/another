import React from "react";
import ReactDOM from "react-dom/client";
import App from "./App";
import MirrorApp from "./MirrorApp";
import Ps5App from "./Ps5App";
import { mirrorIdentity } from "./lib/mirror";
import "./index.css";

ReactDOM.createRoot(document.getElementById("root") as HTMLElement).render(
  <React.StrictMode>
    {mirrorIdentity?.ps5 ? <Ps5App identity={mirrorIdentity} id={mirrorIdentity.ps5} /> : mirrorIdentity ? <MirrorApp identity={mirrorIdentity} /> : <App />}
  </React.StrictMode>,
);
